/*
 * acp_dsp.h —— AMD ACP6x 双麦阵列实时语音增强 DSP 核心（纯 C，零 CoreAudio 依赖）
 *
 * 流水线（48 kHz 固定采样率，512 点 STFT / 256 帧移 = 5.33 ms）：
 *   1. Double 精度一阶 DC 阻断（首帧预热）+ 110 Hz 二阶 Butterworth HPF
 *   2. 双通道幅相校准（HP OMEN 8F06 实测：L/R 硬件反接可校正、g_R ≈ 0.954）
 *   3. 频域宽边 GSC 波束成形（Y0 = (L+R)/2, U = (L-R)/2, 门控 Leaky-NLMS）
 *   4. 双麦复相干空间后置滤波（中高频区分正前人声 vs 离轴风扇/侧向干扰）
 *   5. 空间辅助双窗 MCRA-2 分频底噪估计（0.75–1.5 s 追上风扇阶跃、连续说话零漂移）
 *   6. Decision-Directed 先验 SNR + 温和 Wiener 降噪（地板 -17 dB 防音乐噪声）
 *   7. 频域柔和 Presence EQ + iSTFT OLA + 语音带 VAD 门控 AGC + 逐样本斜坡平滑 + tanh 软限幅
 *
 * RT 安全保证：
 *   - acp_dsp_process() 全程零堆分配、零锁、零 I/O，可安全运行于 CoreAudio RT 线程。
 *   - 任意 CoreAudio BufferFrameSize（32–4096）均由内部固定 256 帧 FIFO 解耦。
 */

#ifndef ACP_DSP_H
#define ACP_DSP_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ACP_DSP_SAMPLE_RATE    48000
#define ACP_DSP_FFT_LOG2       9
#define ACP_DSP_FFT_N          (1 << ACP_DSP_FFT_LOG2)   /* 512 */
#define ACP_DSP_FFT_HALF       (ACP_DSP_FFT_N / 2)       /* 256 */
#define ACP_DSP_BINS           (ACP_DSP_FFT_HALF + 1)    /* 257 */
#define ACP_DSP_HOP            (ACP_DSP_FFT_N / 2)       /* 256 (5.333 ms) */
#define ACP_DSP_LATENCY_FRAMES ACP_DSP_HOP               /* 固有 STFT 算法延迟 */

typedef enum {
    ACP_DSP_MODE_BEAM_NS = 0,  /* 默认：双麦 GSC 波束成形 + 相干后置滤波 + MCRA-2 降噪 + AGC */
    ACP_DSP_MODE_NS_ONLY = 1,  /* 对比：仅宽边求和 + MCRA-2 单通道降噪 + AGC（关 GSC/空间滤波） */
    ACP_DSP_MODE_RAW     = 2   /* 调试：仅 DC 阻断 + 110 Hz HPF 直通（立体声，保留校正后 L/R） */
} AcpDspMode;

typedef struct {
    AcpDspMode mode;
    bool       swap_lr;             /* HP OMEN 8F06 Phase 0 实测：硬件 Ch0=右麦 Ch1=左麦 */
    float      init_gain_r;         /* 右通道初始对齐系数（Phase 0 实测 0.954） */
    float      hpf_hz;              /* 二阶高通截止频率（默认 110 Hz） */
    float      presence_db;         /* 频域 2.5–4.5 kHz 柔和清晰度提升（默认 +3.0 dB，仅语音段） */
    float      gsc_mu;              /* GSC Leaky-NLMS 步长（默认 0.12） */
    float      gsc_leak;            /* GSC 权重泄漏（默认 0.002） */
    float      gsc_wmax;            /* GSC 权重模长上限（默认 2.0） */
    float      spatial_floor;       /* 空间相干后置滤波最大衰减下限（默认 0.42 ≈ -7.5 dB） */
    float      spectral_floor;      /* 频域总增益地板（默认 0.14 ≈ -17 dB，防音乐噪声） */
    float      wiener_beta;         /* 温和过减系数（默认 1.35） */
    float      agc_target_rms;      /* 说话段目标 RMS（默认 0.105 ≈ -19.6 dBFS） */
    float      agc_min_gain;        /* AGC 最小增益（默认 1.5） */
    float      agc_max_gain;        /* AGC 最大增益（默认 22.0） */
    float      noise_gain_ceiling;  /* 噪声被放大后的硬上限（默认 0.032 ≈ -30 dBFS） */
    float      expander_floor;      /* 纯静音段轻度扩展器衰减（默认 0.35 ≈ -9 dB） */
    float      soft_knee;           /* tanh 软限幅拐点（默认 0.78） */
} AcpDspConfig;

typedef struct {
    float    noise_rms;             /* 当前估计的全带底噪 RMS（线性） */
    float    speech_env;            /* 当前慢速语音包络 */
    float    agc_gain;              /* 当前有效 AGC 增益 */
    float    expander_gain;         /* 当前轻度扩展器增益 */
    float    cal_gain_r;            /* 当前自适应通道校准增益 */
    float    speech_prob;           /* 最近一帧语音带平均 SPP [0,1] */
    float    coherence_mid;         /* 最近一帧 1–4 kHz 平均 Re{Gamma_LR} */
    float    snr_db;                /* 最近一帧语音带后验 SNR (dB) */
    bool     vad_active;            /* 当前是否处于语音激活态 */
    uint64_t frames_processed;      /* 累计处理的 STFT 帧数 */
} AcpDspTelemetry;

typedef struct AcpDspState AcpDspState;

/* 填充基于 HP OMEN 8F06 Phase 0 实测标定的默认配置 */
void acp_dsp_default_config(AcpDspConfig *cfg);

/* 创建与销毁（仅在初始化/退出时调用，不在 RT 线程调用） */
AcpDspState *acp_dsp_create(const AcpDspConfig *cfg);
void         acp_dsp_destroy(AcpDspState *st);

/* 重置全部滤波器/底噪/GSC 状态（StartIO/StopIO 时调用，零分配） */
void acp_dsp_reset(AcpDspState *st);

/* 动态切换模式（可选，可在 StartIO 时调用） */
void acp_dsp_set_mode(AcpDspState *st, AcpDspMode mode);

/*
 * 实时处理接口（RT 安全：零 malloc、零锁、零 I/O）
 *   in_s32_lr   : 交错 S32_LE 双声道原始样本（长度 2 * num_frames）
 *   out_f32_lr  : 交错 Float32 双声道输出缓冲（长度 2 * num_frames）
 *   num_frames  : 本次 IO 周期的帧数（支持任意值 1..8192）
 *   master_gain : 系统音量×静音系数（[0, 1]，内部按样本平滑）
 *   startup_fade: 启动淡入包络（<1 时冻结底噪更新，避免淡入砸塌底噪）
 */
void acp_dsp_process_s32(AcpDspState *st,
                         const int32_t *in_s32_lr,
                         float *out_f32_lr,
                         uint32_t num_frames,
                         float master_gain,
                         bool freeze_noise);

/* 读取轻量遥测快照（纯内存拷贝，无锁安全） */
void acp_dsp_get_telemetry(const AcpDspState *st, AcpDspTelemetry *out);

#ifdef __cplusplus
}
#endif

#endif /* ACP_DSP_H */
