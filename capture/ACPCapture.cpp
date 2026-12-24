/*
 * ACPCapture.kext v0.2.0 —— AMD ACP6.x PDM 内置麦克风采集（硬件 DMA + 导出 PCM）
 *
 * 设计要点（对照 Linux sound/soc/amd/ps/ps-pdm-dma.c）：
 *   1. 32 KB 物理连续 DMA 环（8 个 4 KB 页），页表写进 ACP SRAM 0x03800000，
 *      通过 SCRATCH_REG_0 窗口访问。
 *   2. RINGBUFADDR = 0x04000000（PDM_MEM_WINDOW_START），即 ATU 组 1 映射出的 AXI 窗口。
 *   3. CLK_CTRL = 7、MISC_CTRL 增益 3、NO_OF_CHANNELS = 0 (TWO_CH)、DECIMATION = 2、
 *      FIFO_FLUSH 先清一次（消开录爆音），再 PDM_ENABLE=1 / DMA_ENABLE=1。
 *   4. 10 ms 定时器读 64 位 LINEARYPOSITIONCNTR（防高低位撕裂），8 字节帧对齐后搬进
 *      4 MB 软件环；用户态通过 IOUserClient 映射这 4 MB 直接读。
 *
 * v0.2.0 稳定性与性能修复：
 *   - 修复 timerTick() 在 linear == fLastLinear 时早返回漏重设定时器导致永久停摆的 Bug；
 *   - 64 位 LINEARPOSITIONCNTR 改用 hi1/lo/hi2 重读循环，消除 3.1 小时 4 GB 回绕撕裂；
 *   - 掉队保护修正拷贝起点至最新一圈，且强制 8 字节立体声帧对齐防声道错位；
 *   - 增加 IOCommandGate 串行化 externalMethod 与 timerTick() 并发；
 *   - kMethodGetStatus 热路径移除高频 publishStatus()（改为 2 秒节流 + 状态切换时发布），
 *     消除每秒百次 IORegistry 锁与内核堆分配；
 *   - start() 保持绝对惰性（开机绝不碰硬件寄存器，零硬件复位风险）。
 *
 * 格式：S32_LE / 2ch / 48000 Hz（每帧 8 字节）。
 */

#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOCommandGate.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <IOKit/IOUserClient.h>
#include <kern/clock.h>

#include "acp63_regs.h"

#define LOG(fmt, ...) IOLog("ACPCapture: " fmt "\n", ##__VA_ARGS__)
#define PUB32(key, val)  this->setProperty(key, (unsigned long long)(val), 32)
#define PUB64(key, val)  this->setProperty(key, (unsigned long long)(val), 64)

static const UInt32 kRingBytes       = 32768;             /* DMA 环：32 KB */
static const UInt32 kPeriodBytes     = 8192;              /* 水位 = 一个周期 */
static const UInt32 kCapBytes        = 4 * 1024 * 1024;   /* 软件环：4 MB ≈ 10.9 秒 */
static const UInt32 kMemWindow       = 0x04000000;        /* PDM_MEM_WINDOW_START */
static const UInt32 kPteBase         = 0x03800000;        /* ACP_SRAM_PTE_OFFSET */
static const UInt32 kFrameBytes      = 8;                 /* S32_LE × 2ch */
static const UInt64 kPublishPeriodNs = 2000000000ULL;     /* IORegistry 属性节流 2 s */

enum {
    kMethodGetStatus = 0,   /* out: writeBytes lo, hi, lastLinear, dmaEnable */
    kMethodReset     = 1,
    kMethodStart     = 2,
    kMethodStop      = 3,
    kMethodInfo      = 4,   /* out: ringBytes, capBytes, pages */
    kMethodArm       = 5,   /* 只写 PTE（不碰 ATU/环/DMA） */
    kMethodRing      = 6,   /* 只写环缓冲寄存器 + ATU 组使能 */
    kMethodInit      = 7,   /* 映射 BAR + 申请内存（唯一碰硬件的"初始化"） */
    kMethodSnap      = 8,   /* 把 DMA 环原样拷到软件环（诊断用） */
    kMethodPublish   = 9,   /* 显式立即刷新 IORegistry 诊断属性 */
};

struct StatusSnapshot {
    UInt64 writeBytes;
    UInt64 lastLinear;
    UInt32 dmaEnable;
    bool   needPublish;
};

class ACPCapture;

class ACPCaptureUserClient : public IOUserClient
{
    OSDeclareDefaultStructors(ACPCaptureUserClient)

public:
    bool initWithTask(task_t owningTask, void *securityID, UInt32 type,
                      OSDictionary *properties = nullptr) override;
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    IOReturn clientClose() override;
    IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options,
                                 IOMemoryDescriptor **memory) override;
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                            IOExternalMethodDispatch *dispatch = nullptr,
                            OSObject *target = nullptr, void *reference = nullptr) override;

private:
    ACPCapture *fProvider = nullptr;
};

class ACPCapture : public IOService
{
    OSDeclareDefaultStructors(ACPCapture)

public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    bool init(OSDictionary *dict = nullptr) override;
    IOReturn setPowerState(unsigned long powerStateOrdinal, IOService *whatDevice) override;

    /* 经 IOCommandGate 串行化的对外入口 */
    IOReturn initHardware();
    bool     isInit() const { return fInited; }
    IOReturn startCaptureGated();
    IOReturn stopCaptureGated();
    IOReturn programPteGated();
    IOReturn ringOnlyGated();
    IOReturn snapshotRingGated();
    IOReturn getStatusGated(StatusSnapshot *out);
    IOReturn publishStatusGated();

    IOMemoryDescriptor *capBuffer() const { return fCapBuf; }

private:
    IOPCIDevice              *fPci      = nullptr;
    IOMemoryMap              *fMap      = nullptr;
    volatile UInt8           *fBase     = nullptr;
    IOByteCount               fBarLen   = 0;

    IOBufferMemoryDescriptor *fDmaBuf   = nullptr;   /* 32 KB 物理连续 */
    IOBufferMemoryDescriptor *fCapBuf   = nullptr;   /* 4 MB 软件环 */
    IOTimerEventSource       *fTimer    = nullptr;
    IOCommandGate            *fGate     = nullptr;
    IOWorkLoop               *fWorkLoop = nullptr;
    bool                      fOwnWL    = false;

    UInt64 fWriteBytes     = 0;
    UInt64 fSkipRem        = 0;
    UInt64 fLastLinear     = 0;
    UInt64 fLastPublishNs  = 0;
    UInt32 fPages          = 0;
    UInt32 fTicks          = 0;
    UInt32 fStallTicks     = 0;
    UInt32 fOverruns       = 0;
    UInt32 fLastDmaEnable  = 0;
    UInt32 fSleepCount     = 0;
    UInt32 fWakeCount      = 0;
    bool   fRunning        = false;
    bool   fInited         = false;
    bool   fResumeAfterWake = false;

    UInt32   rd32(UInt32 off) const;
    void     wr32(UInt32 off, UInt32 val);
    UInt64   linearNow() const;
    UInt64   uptimeNs() const;
    bool     powerOnAndSetup();
    void     ensureAcpPoweredOn();
    IOReturn programPteLocked();
    IOReturn ringOnlyLocked();
    IOReturn enableDmaLocked();
    IOReturn startCaptureLocked();
    IOReturn stopCaptureLocked();
    IOReturn snapshotRingLocked();
    void     publishStatusLocked();
    void     copyOut(UInt64 from, UInt64 to, UInt32 len);
    void     timerTick();

    static IOReturn gateDispatch(OSObject *owner, void *arg0, void *arg1, void *arg2, void *arg3);
};

OSDefineMetaClassAndStructors(ACPCapture, IOService)
OSDefineMetaClassAndStructors(ACPCaptureUserClient, IOUserClient)

/* ------------------------------------------------------------------ */
/* 寄存器访问与时间辅助                                                */
/* ------------------------------------------------------------------ */

UInt32 ACPCapture::rd32(UInt32 off) const
{
    if (!fBase || off + 4 > fBarLen) return 0xDEADBEEF;
    return *(volatile UInt32 *)(fBase + off);
}

void ACPCapture::wr32(UInt32 off, UInt32 val)
{
    if (!fBase || off + 4 > fBarLen) return;
    *(volatile UInt32 *)(fBase + off) = val;
    OSSynchronizeIO();
}

/* 64 位线性字节计数器的防撕裂读：避免 3.1 小时 4 GB 回绕时高/低 32 位不一致 */
UInt64 ACPCapture::linearNow() const
{
    for (int i = 0; i < 4; i++) {
        UInt32 hi1 = rd32(ACP_WOV_RX_LINEARPOSITIONCNTR_HIGH);
        UInt32 lo  = rd32(ACP_WOV_RX_LINEARPOSITIONCNTR_LOW);
        UInt32 hi2 = rd32(ACP_WOV_RX_LINEARPOSITIONCNTR_HIGH);
        if (hi1 == hi2) {
            return ((UInt64)hi1 << 32) | (UInt64)lo;
        }
    }
    return ((UInt64)rd32(ACP_WOV_RX_LINEARPOSITIONCNTR_HIGH) << 32)
         |  (UInt64)rd32(ACP_WOV_RX_LINEARPOSITIONCNTR_LOW);
}

UInt64 ACPCapture::uptimeNs() const
{
    uint64_t now = 0, ns = 0;
    clock_get_uptime(&now);
    absolutetime_to_nanoseconds(now, &ns);
    return (UInt64)ns;
}

/* ------------------------------------------------------------------ */
/* 硬件操作（调用者均处于 fWorkLoop / fGate 串行上下文）               */
/* ------------------------------------------------------------------ */

void ACPCapture::ensureAcpPoweredOn()
{
    if (!fBase) return;
    if (fPci) {
        fPci->setMemoryEnable(true);
        fPci->setBusMasterEnable(true);
    }
    IOSleep(10);
    UInt32 pg = rd32(ACP_PGFSM_STATUS);
    if (pg == 0xFFFFFFFFu && fPci) {
        fPci->setMemoryEnable(true);
        fPci->setBusMasterEnable(true);
        IOSleep(10);
        pg = rd32(ACP_PGFSM_STATUS);
    }
    if (pg != 0xFFFFFFFFu && (pg & ACP_PGFSM_STATUS_MASK) != ACP_POWERED_ON) {
        wr32(ACP_PGFSM_CONTROL, ACP_PGFSM_CNTL_POWER_ON_MASK);
        for (int i = 0; i < 50; i++) {
            if ((rd32(ACP_PGFSM_STATUS) & ACP_PGFSM_STATUS_MASK) == ACP_POWERED_ON) break;
            IOSleep(1);
        }
        wr32(ACP_SOFT_RESET, 1);
        for (int i = 0; i < 20; i++) {
            if (rd32(ACP_SOFT_RESET) & (1u << 16)) break;
            IOSleep(1);
        }
        wr32(ACP_SOFT_RESET, 0);
        for (int i = 0; i < 20; i++) {
            if ((rd32(ACP_SOFT_RESET) & (1u << 16)) == 0) break;
            IOSleep(1);
        }
    }
}

bool ACPCapture::powerOnAndSetup()
{
    fPci->setMemoryEnable(true);
    fPci->setBusMasterEnable(true);          /* DMA 必需 */

    fMap = fPci->mapDeviceMemoryWithIndex(0, kIOMapAnywhere);
    if (!fMap) { LOG("mapDeviceMemoryWithIndex 失败"); return false; }
    fBase = (volatile UInt8 *)fMap->getVirtualAddress();
    ensureAcpPoweredOn();

    fDmaBuf = IOBufferMemoryDescriptor::withOptions(
                  kIOMemoryPhysicallyContiguous | kIOMemoryUnshared,
                  kRingBytes, PAGE_SIZE);
    if (!fDmaBuf) { LOG("DMA 缓冲申请失败"); return false; }
    if (fDmaBuf->prepare(kIODirectionIn) != kIOReturnSuccess) {
        LOG("DMA 缓冲 prepare 失败"); return false;
    }
    bzero(fDmaBuf->getBytesNoCopy(), kRingBytes);
    fPages = kRingBytes / PAGE_SIZE;

    fCapBuf = IOBufferMemoryDescriptor::withCapacity(kCapBytes, kIODirectionInOut);
    if (!fCapBuf) { LOG("软件环申请失败"); return false; }
    bzero(fCapBuf->getBytesNoCopy(), kCapBytes);

    LOG("setup: bar=0x%llX len=0x%llX dma=%p(%u pages) cap=%u",
        (unsigned long long)fPci->getDeviceMemoryWithIndex(0)->getPhysicalAddress(),
        (unsigned long long)fBarLen, fDmaBuf->getBytesNoCopy(),
        (unsigned)fPages, (unsigned)kCapBytes);
    return true;
}

IOReturn ACPCapture::programPteLocked()
{
    if (!fDmaBuf) return kIOReturnNotReady;
    IOPhysicalAddress addr = fDmaBuf->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone);
    if (!addr) { LOG("拿不到 DMA 物理地址"); return kIOReturnNoMemory; }

    wr32(ACPAXI2AXI_ATU_BASE_ADDR_GRP_1, kPteBase | 0x80000000u);
    wr32(ACPAXI2AXI_ATU_PAGE_SIZE_GRP_1, 2 /* 4 KB */);

    UInt32 val = 0;
    IOPhysicalAddress pa = addr;
    for (UInt32 i = 0; i < fPages; i++) {
        wr32(ACP_SCRATCH_REG_0 + val,     (UInt32)(pa & 0xFFFFFFFFu));
        wr32(ACP_SCRATCH_REG_0 + val + 4, (UInt32)((pa >> 32) | 0x80000000u));
        val += 8;
        pa  += PAGE_SIZE;
    }
    /* 读回一次刷掉 posted write，确保页表落地后再启动 DMA */
    (void)rd32(ACP_SCRATCH_REG_0);
    LOG("PTE: phys=0x%llX pages=%u", (unsigned long long)addr, (unsigned)fPages);
    return kIOReturnSuccess;
}

IOReturn ACPCapture::ringOnlyLocked()
{
    wr32(ACP_WOV_RX_RINGBUFADDR,         kMemWindow);
    wr32(ACP_WOV_RX_RINGBUFSIZE,         kRingBytes);
    wr32(ACP_WOV_RX_INTR_WATERMARK_SIZE, kPeriodBytes);
    wr32(ACPAXI2AXI_ATU_CTRL,            1);
    LOG("ring: addr=0x%X size=%u wm=%u ATU_CTRL=%u",
        (unsigned)kMemWindow, (unsigned)kRingBytes, (unsigned)kPeriodBytes,
        (unsigned)rd32(ACPAXI2AXI_ATU_CTRL));
    return kIOReturnSuccess;
}

IOReturn ACPCapture::enableDmaLocked()
{
    ringOnlyLocked();

    wr32(ACP_WOV_CLK_CTRL, ACP_PDM_CLK_FREQ_MASK);
    UInt32 misc = rd32(ACP_WOV_MISC_CTRL);
    misc &= ~(3u << 3);
    misc |=  (3u << 3);                  /* pdm_gain 默认 3 */
    wr32(ACP_WOV_MISC_CTRL, misc);

    /* TWO_CH -> ch_mask = 0x00；DECIMATION_FACTOR = 2 */
    wr32(ACP_WOV_PDM_NO_OF_CHANNELS,     0x00);
    wr32(ACP_WOV_PDM_DECIMATION_FACTOR,  2);

    /* 消爆音：先冲 FIFO，等时钟稳定，再开采集 */
    wr32(ACP_WOV_PDM_FIFO_FLUSH, 1);
    IOSleep(20);

    wr32(ACP_WOV_PDM_ENABLE,     1);
    wr32(ACP_WOV_PDM_DMA_ENABLE, 1);

    for (int i = 0; i < 100; i++) {
        UInt32 st = rd32(ACP_WOV_PDM_DMA_ENABLE);
        if ((st & 0x02) == 0x02) {
            fLastDmaEnable = st;
            LOG("DMA 已运行（%d ms）", i);
            return kIOReturnSuccess;
        }
        IOSleep(1);
    }
    fLastDmaEnable = rd32(ACP_WOV_PDM_DMA_ENABLE);
    LOG("DMA 启动超时：PDM_ENABLE=0x%X DMA_ENABLE=0x%X ERR=0x%X",
        rd32(ACP_WOV_PDM_ENABLE), fLastDmaEnable, rd32(ACP_WOV_ERROR_STATUS_REGISTER));
    return kIOReturnTimeout;
}

IOReturn ACPCapture::startCaptureLocked()
{
    if (fRunning) return kIOReturnSuccess;
    if (programPteLocked() != kIOReturnSuccess) return kIOReturnNoMemory;
    IOReturn r = enableDmaLocked();
    if (r != kIOReturnSuccess) return r;

    fLastLinear = linearNow() & ~((UInt64)kFrameBytes - 1);
    fWriteBytes = 0;
    /* 前 100 ms 硬件稳定期丢弃（配合 FIFO_FLUSH + 20 ms 稳定及用户态首帧 DC 预热，
     * 既完全消爆音又把 Siri 开头静音缩短 100 ms） */
    fSkipRem    = (UInt64)(48000 / 10) * kFrameBytes;
    fStallTicks = 0;
    fOverruns   = 0;
    fRunning    = true;

    if (fTimer) {
        fTimer->enable();
        fTimer->setTimeoutUS(10000);
    }
    publishStatusLocked();
    LOG("采集已开始 lastLinear=%llu", (unsigned long long)fLastLinear);
    return kIOReturnSuccess;
}

IOReturn ACPCapture::stopCaptureLocked()
{
    if (!fRunning) return kIOReturnSuccess;
    fRunning = false;
    if (fTimer) fTimer->cancelTimeout();

    wr32(ACP_WOV_PDM_DMA_ENABLE, 0x02);
    for (int i = 0; i < 100; i++) {
        UInt32 st = rd32(ACP_WOV_PDM_DMA_ENABLE);
        fLastDmaEnable = st;
        if ((st & 0x02) == 0) break;
        IOSleep(1);
    }
    wr32(ACP_WOV_PDM_ENABLE, 0);
    wr32(ACP_WOV_PDM_FIFO_FLUSH, 1);
    publishStatusLocked();
    LOG("采集已停止 ticks=%u stalls=%u overruns=%u",
        (unsigned)fTicks, (unsigned)fStallTicks, (unsigned)fOverruns);
    return kIOReturnSuccess;
}

IOReturn ACPCapture::snapshotRingLocked()
{
    if (!fDmaBuf || !fCapBuf) return kIOReturnNotReady;
    const void *src = fDmaBuf->getBytesNoCopy();
    void *dst = fCapBuf->getBytesNoCopy();
    if (!src || !dst) return kIOReturnNotReady;
    memcpy(dst, src, kRingBytes);
    fWriteBytes = kRingBytes;
    setProperty("snapBytes", (unsigned long long)kRingBytes, 32);
    publishStatusLocked();
    return kIOReturnSuccess;
}

void ACPCapture::copyOut(UInt64 from, UInt64 to, UInt32 len)
{
    const UInt8 *src = (const UInt8 *)fDmaBuf->getBytesNoCopy();
    UInt8 *dst = (UInt8 *)fCapBuf->getBytesNoCopy();
    if (!src || !dst) return;

    while (len) {
        UInt32 so  = (UInt32)(from % kRingBytes);
        UInt32 dof = (UInt32)(to % kCapBytes);
        UInt32 n   = len;
        if (n > kRingBytes - so) n = kRingBytes - so;
        if (n > kCapBytes - dof) n = kCapBytes - dof;
        memcpy(dst + dof, src + so, n);
        from += n; to += n; len -= n;
    }
}

void ACPCapture::timerTick()
{
    fTicks++;
    if (!fRunning) return;

    /* 按 8 字节（S32_LE × 2ch）向下对齐，彻底杜绝 L/R 声道半帧错位 */
    UInt64 linear = linearNow() & ~((UInt64)kFrameBytes - 1);

    if (linear == fLastLinear) {
        /* 关键修复：即使本拍硬件位置未前进，也必须续期定时器，绝不能早返回停摆！ */
        fStallTicks++;
        if (fTimer) fTimer->setTimeoutUS(10000);
        return;
    }

    if (linear < fLastLinear) {
        /* 异常计数器回退（例如睡眠唤醒硬件复位）：重同步基准并继续运行 */
        fLastLinear = linear;
        fStallTicks++;
        if (fTimer) fTimer->setTimeoutUS(10000);
        return;
    }

    UInt64 delta   = linear - fLastLinear;
    UInt64 srcFrom = fLastLinear;
    if (delta > kRingBytes) {
        /* 掉队保护：从最新一圈起点拷，而非过期的 fLastLinear */
        srcFrom = linear - kRingBytes;
        delta   = kRingBytes;
        fOverruns++;
    }

    /* 先消费硬件启动丢弃窗口；窗口内不推进 fWriteBytes，避免软件环写入全零 */
    if (fSkipRem > 0) {
        if (delta <= fSkipRem) {
            fSkipRem -= delta;
            delta = 0;
        } else {
            srcFrom += fSkipRem;
            delta   -= fSkipRem;
            fSkipRem = 0;
        }
    }

    if (delta > 0) {
        copyOut(srcFrom, fWriteBytes, (UInt32)delta);
        fWriteBytes += delta;
    }
    fLastLinear = linear;

    if (fTimer) fTimer->setTimeoutUS(10000);
}

void ACPCapture::publishStatusLocked()
{
    fLastPublishNs = uptimeNs();
    if (fBase) {
        fLastDmaEnable = rd32(ACP_WOV_PDM_DMA_ENABLE);
    }
    setProperty("running",     (bool)fRunning);
    setProperty("writeBytes",  (unsigned long long)fWriteBytes, 64);
    setProperty("lastLinear",  (unsigned long long)fLastLinear, 64);
    setProperty("dmaEnable",   (unsigned long long)fLastDmaEnable, 32);
    setProperty("ticks",       (unsigned long long)fTicks, 32);
    setProperty("stallTicks",  (unsigned long long)fStallTicks, 32);
    setProperty("overruns",    (unsigned long long)fOverruns, 32);
    if (fBase) {
        setProperty("linearNow", linearNow(), 64);
        setProperty("ringAddr",  (unsigned long long)rd32(ACP_WOV_RX_RINGBUFADDR), 32);
        setProperty("ringSize",  (unsigned long long)rd32(ACP_WOV_RX_RINGBUFSIZE), 32);
        setProperty("atuBase",   (unsigned long long)rd32(ACPAXI2AXI_ATU_BASE_ADDR_GRP_1), 32);
        setProperty("atuPage",   (unsigned long long)rd32(ACPAXI2AXI_ATU_PAGE_SIZE_GRP_1), 32);
        setProperty("atuCtrl",   (unsigned long long)rd32(ACPAXI2AXI_ATU_CTRL), 32);
        setProperty("clkCtrl",   (unsigned long long)rd32(ACP_WOV_CLK_CTRL), 32);
        setProperty("miscCtrl",  (unsigned long long)rd32(ACP_WOV_MISC_CTRL), 32);
    }
}

/* ------------------------------------------------------------------ */
/* IOCommandGate 分发                                                  */
/* ------------------------------------------------------------------ */

enum GateOp {
    kGateStart = 1,
    kGateStop,
    kGateArm,
    kGateRing,
    kGateSnap,
    kGateStatus,
    kGatePublish,
};

IOReturn ACPCapture::gateDispatch(OSObject *owner, void *arg0, void *arg1, void *arg2, void *arg3)
{
    (void)arg2; (void)arg3;
    ACPCapture *self = OSDynamicCast(ACPCapture, owner);
    if (!self) return kIOReturnBadArgument;

    GateOp op = (GateOp)(uintptr_t)arg0;
    switch (op) {
    case kGateStart:   return self->startCaptureLocked();
    case kGateStop:    return self->stopCaptureLocked();
    case kGateArm:     return self->programPteLocked();
    case kGateRing:    return self->ringOnlyLocked();
    case kGateSnap:    return self->snapshotRingLocked();
    case kGatePublish: self->publishStatusLocked(); return kIOReturnSuccess;
    case kGateStatus: {
        StatusSnapshot *out = (StatusSnapshot *)arg1;
        if (!out) return kIOReturnBadArgument;
        out->writeBytes = self->fWriteBytes;
        out->lastLinear = self->fLastLinear;
        out->dmaEnable  = self->fLastDmaEnable;
        /* 热路径节流：空闲查询（如 acpcap --status）或距上次发布 >= 2 秒时才刷 IORegistry */
        UInt64 now = self->uptimeNs();
        if (!self->fRunning || now - self->fLastPublishNs >= kPublishPeriodNs) {
            self->publishStatusLocked();
            out->dmaEnable = self->fLastDmaEnable;
        }
        return kIOReturnSuccess;
    }
    default:
        return kIOReturnUnsupported;
    }
}

IOReturn ACPCapture::startCaptureGated()
{
    return fGate ? fGate->runAction(gateDispatch, (void *)(uintptr_t)kGateStart) : kIOReturnNotReady;
}

IOReturn ACPCapture::stopCaptureGated()
{
    return fGate ? fGate->runAction(gateDispatch, (void *)(uintptr_t)kGateStop) : kIOReturnSuccess;
}

IOReturn ACPCapture::programPteGated()
{
    return fGate ? fGate->runAction(gateDispatch, (void *)(uintptr_t)kGateArm) : kIOReturnNotReady;
}

IOReturn ACPCapture::ringOnlyGated()
{
    return fGate ? fGate->runAction(gateDispatch, (void *)(uintptr_t)kGateRing) : kIOReturnNotReady;
}

IOReturn ACPCapture::snapshotRingGated()
{
    return fGate ? fGate->runAction(gateDispatch, (void *)(uintptr_t)kGateSnap) : kIOReturnNotReady;
}

IOReturn ACPCapture::publishStatusGated()
{
    return fGate ? fGate->runAction(gateDispatch, (void *)(uintptr_t)kGatePublish) : kIOReturnNotReady;
}

IOReturn ACPCapture::getStatusGated(StatusSnapshot *out)
{
    if (!out) return kIOReturnBadArgument;
    if (!fGate) {
        out->writeBytes = fWriteBytes;
        out->lastLinear = fLastLinear;
        out->dmaEnable  = fLastDmaEnable;
        return kIOReturnSuccess;
    }
    return fGate->runAction(gateDispatch, (void *)(uintptr_t)kGateStatus, out);
}

/* ------------------------------------------------------------------ */
/* 生命周期                                                            */
/* ------------------------------------------------------------------ */

bool ACPCapture::init(OSDictionary *dict)
{
    if (!IOService::init(dict)) return false;
    return true;
}

bool ACPCapture::start(IOService *provider)
{
    if (!IOService::start(provider)) return false;

    fPci = OSDynamicCast(IOPCIDevice, provider);
    if (!fPci) { LOG("provider 不是 IOPCIDevice"); return false; }

    IODeviceMemory *mem = fPci->getDeviceMemoryWithIndex(0);
    if (!mem) { LOG("没有 BAR0"); return false; }
    fBarLen = mem->getLength();

    /* ★ 保持绝对惰性：不 enable memory、不 map、不申请内存、不建定时器。
       所有硬件动作都由用户态触发，开机绝不引起硬件复位。 */
    static IOPMPowerState kAcpPowerStates[2] = {
        { kIOPMPowerStateVersion1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
        { kIOPMPowerStateVersion1, kIOPMDeviceUsable, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 }
    };
    PMinit();
    provider->joinPMtree(this);
    registerPowerDriver(this, kAcpPowerStates, 2);

    setProperty("state", "loaded");
    setProperty("driverVersion", "0.2.3");
    PUB32("stage", 0);
    PUB32("sleepCount", 0);
    PUB32("wakeCount", 0);
    PUB32("revision", fPci->configRead8(kIOPCIConfigRevisionID));
    PUB64("barLen", fBarLen);
    LOG("start() v0.2.3: 仅加载，未碰硬件（BAR0 len=0x%llX）", (unsigned long long)fBarLen);
    registerService();
    return true;
}

IOReturn ACPCapture::setPowerState(unsigned long powerStateOrdinal, IOService *whatDevice)
{
    (void)whatDevice;
    if (powerStateOrdinal == 0) {
        fSleepCount++;
        if (fInited) {
            fResumeAfterWake = fRunning;
            if (fRunning) {
                stopCaptureGated();
            }
            if (fPci) {
                fPci->setBusMasterEnable(false);
            }
        }
        PUB32("sleepCount", fSleepCount);
    } else {
        fWakeCount++;
        if (fInited) {
            ensureAcpPoweredOn();
            if (fResumeAfterWake) {
                fResumeAfterWake = false;
                startCaptureGated();
            } else {
                publishStatusGated();
            }
        }
        PUB32("wakeCount", fWakeCount);
    }
    return kIOPMAckImplied;
}

IOReturn ACPCapture::initHardware()
{
    if (fInited) return kIOReturnSuccess;
    if (!powerOnAndSetup()) return kIOReturnNoMemory;

    fWorkLoop = getWorkLoop();
    if (!fWorkLoop) {
        fWorkLoop = IOWorkLoop::workLoop();
        fOwnWL = (fWorkLoop != nullptr);
    }
    if (!fWorkLoop) { LOG("拿不到 workloop"); return kIOReturnNoResources; }

    fGate = IOCommandGate::commandGate(this);
    if (!fGate) { LOG("IOCommandGate 创建失败"); return kIOReturnNoMemory; }
    if (fWorkLoop->addEventSource(fGate) != kIOReturnSuccess) {
        LOG("IOCommandGate 加入 workloop 失败");
        fGate->release(); fGate = nullptr;
        return kIOReturnNoResources;
    }

    fTimer = IOTimerEventSource::timerEventSource(this,
                 OSMemberFunctionCast(IOTimerEventSource::Action,
                                      this, &ACPCapture::timerTick));
    if (!fTimer) { LOG("定时器创建失败"); return kIOReturnNoMemory; }
    if (fWorkLoop->addEventSource(fTimer) != kIOReturnSuccess) {
        LOG("定时器加入 workloop 失败");
        fTimer->release(); fTimer = nullptr;
        return kIOReturnNoResources;
    }
    fTimer->enable();

    fInited = true;
    setProperty("state", "inited");
    publishStatusGated();
    LOG("initHardware() v0.2.0: BAR 已映射、DMA 缓冲 %u B、软件环 %u B",
        (unsigned)kRingBytes, (unsigned)kCapBytes);
    return kIOReturnSuccess;
}

void ACPCapture::stop(IOService *provider)
{
    stopCaptureGated();
    PMstop();
    if (fTimer) {
        fTimer->disable();
        if (fWorkLoop) fWorkLoop->removeEventSource(fTimer);
        fTimer->release(); fTimer = nullptr;
    }
    if (fGate) {
        if (fWorkLoop) fWorkLoop->removeEventSource(fGate);
        fGate->release(); fGate = nullptr;
    }
    if (fWorkLoop && fOwnWL) { fWorkLoop->release(); }
    fWorkLoop = nullptr; fOwnWL = false;
    if (fDmaBuf) { fDmaBuf->complete(kIODirectionIn); fDmaBuf->release(); fDmaBuf = nullptr; }
    if (fCapBuf) { fCapBuf->release(); fCapBuf = nullptr; }
    if (fMap) { fMap->release(); fMap = nullptr; fBase = nullptr; }
    fPci = nullptr;
    IOService::stop(provider);
}

/* ------------------------------------------------------------------ */
/* UserClient                                                          */
/* ------------------------------------------------------------------ */

bool ACPCaptureUserClient::initWithTask(task_t owningTask, void *securityID,
                                        UInt32 type, OSDictionary *properties)
{
    if (!IOUserClient::initWithTask(owningTask, securityID, type, properties))
        return false;
    if (!owningTask) return false;
    fProvider = nullptr;
    return true;
}

bool ACPCaptureUserClient::start(IOService *provider)
{
    if (!IOUserClient::start(provider)) return false;
    fProvider = OSDynamicCast(ACPCapture, provider);
    return fProvider != nullptr;
}

void ACPCaptureUserClient::stop(IOService *provider)
{
    fProvider = nullptr;
    IOUserClient::stop(provider);
}

IOReturn ACPCaptureUserClient::clientClose()
{
    fProvider = nullptr;
    terminate();
    return kIOReturnSuccess;
}

IOReturn ACPCaptureUserClient::clientMemoryForType(UInt32 type, IOOptionBits *options,
                                                   IOMemoryDescriptor **memory)
{
    if (type != 0 || !fProvider) return kIOReturnBadArgument;
    IOMemoryDescriptor *buf = fProvider->capBuffer();
    if (!buf) return kIOReturnNoMemory;
    buf->retain();
    *memory = buf;
    *options = 0;
    return kIOReturnSuccess;
}

IOReturn ACPCaptureUserClient::externalMethod(uint32_t selector,
                                              IOExternalMethodArguments *args,
                                              IOExternalMethodDispatch *dispatch,
                                              OSObject *target, void *reference)
{
    (void)dispatch; (void)target; (void)reference;
    if (!fProvider) return kIOReturnNotOpen;

    if (selector == kMethodInit) return fProvider->initHardware();
    if (selector != kMethodGetStatus && selector != kMethodInfo && !fProvider->isInit())
        return kIOReturnNotReady;

    switch (selector) {
    case kMethodGetStatus: {
        if (args->scalarOutputCount < 4) return kIOReturnBadArgument;
        StatusSnapshot snap = { 0, 0, 0, false };
        IOReturn r = fProvider->getStatusGated(&snap);
        if (r != kIOReturnSuccess) return r;
        args->scalarOutput[0] = (UInt64)(UInt32)(snap.writeBytes & 0xFFFFFFFFu);
        args->scalarOutput[1] = (UInt64)(UInt32)(snap.writeBytes >> 32);
        args->scalarOutput[2] = snap.lastLinear;
        args->scalarOutput[3] = snap.dmaEnable;
        return kIOReturnSuccess;
    }
    case kMethodReset:
        return kIOReturnSuccess;
    case kMethodStart:
        return fProvider->startCaptureGated();
    case kMethodStop:
        return fProvider->stopCaptureGated();
    case kMethodArm:
        return fProvider->programPteGated();
    case kMethodRing:
        return fProvider->ringOnlyGated();
    case kMethodSnap:
        return fProvider->snapshotRingGated();
    case kMethodPublish:
        return fProvider->publishStatusGated();
    case kMethodInfo: {
        if (args->scalarOutputCount < 3) return kIOReturnBadArgument;
        args->scalarOutput[0] = kRingBytes;
        args->scalarOutput[1] = kCapBytes;
        args->scalarOutput[2] = PAGE_SIZE;
        return kIOReturnSuccess;
    }
    default:
        return kIOReturnUnsupported;
    }
}
