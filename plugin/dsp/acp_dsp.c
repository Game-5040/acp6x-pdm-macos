/*
 * acp_dsp.c —— AMD ACP6x 双麦阵列实时语音增强 DSP 实现
 *
 * 关键参数依据 Phase 0 真机实测（HP OMEN 16 8F06，2026-12-16）：
 *   - 直流偏置：L ≈ -0.145 FS，R ≈ -0.430 FS
 *   - 物理麦距：d_eff ≈ 2.6–3.0 cm（±3.63 smp），硬件 Ch0=右麦 / Ch1=左麦
 *   - 交流增益比：g_R ≈ 0.954 (-0.41 dB)
 *   - 风扇噪声（01_fan）：宽带分布（300–8k Hz 均约 -55 dBFS），且带固定 TDOA ≈ -2.46 smp
 *     在 120–2000 Hz 高相干（0.80–0.95）→ 非常适合 GSC 频域抵消；
 *     在 2k–8k Hz Re{Gamma_LR} 跌至 +0.18 / -0.33（正前方语音 +0.51 / +0.59）→ 非常适合相干后置滤波。
 */

#include "acp_dsp.h"

#include <Accelerate/Accelerate.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#define kPi        3.14159265358979323846
#define kTwoPi     6.28318530717958647692
#define kEps       1.0e-12f
#define kS32Scale  (1.0 / 2147483648.0)

/* 内部 FIFO 容量：足够容纳最大单次 4096 帧 + STFT 重叠余量 */
#define kFifoCap   8192

/* 帧率 = 48000 / 256 = 187.5 Hz，每帧 dt = 5.3333 ms */
#define kFrameDt   ((float)ACP_DSP_HOP / (float)ACP_DSP_SAMPLE_RATE)

/* 双窗 MCRA-2 子窗口长度：140 帧 ≈ 0.75 s，双窗跨度 0.75–1.50 s
 * 1.5 s 内快速追上风扇变档；语音段则由精确冻结(ad_tilde=1.0)防连续说话漂移 */
#define kMinWinFrames 140

/* 冷启动底噪快速收敛帧数：24 帧 ≈ 128 ms */
#define kInitNoiseFrames 24

/* VAD hangover 帧数：56 帧 ≈ 300 ms */
#define kVadHoldFrames 56

struct AcpDspState {
    AcpDspConfig cfg;
    FFTSetup     fft;

    /* sqrt(Hann) 窗 + 频率表 + Presence 曲线 + GSC 限幅表 */
    float win[ACP_DSP_FFT_N];
    float presence_curve[ACP_DSP_BINS];
    float gsc_wmax_bin[ACP_DSP_BINS];
    float spatial_weight[ACP_DSP_BINS];

    /* 前端时域滤波器（double 精度，防止大直流偏置引起单精度漂移） */
    bool   dc_primed[2];
    double dc_x1[2];
    double dc_y1[2];
    double hp_b0, hp_b1, hp_b2, hp_a1, hp_a2;
    double hp_z1[2], hp_z2[2];

    /* 慢速通道增益校准 */
    float cal_gain_r;

    /* STFT 帧级缓冲（零 malloc） */
    float in_prev_l[ACP_DSP_HOP];
    float in_prev_r[ACP_DSP_HOP];
    float ola_prev[ACP_DSP_HOP];

    /* 任意 BufferFrameSize 适配 FIFO（仅存放待满 256 帧的输入与已合成的输出） */
    float in_fifo_l[kFifoCap];
    float in_fifo_r[kFifoCap];
    uint32_t in_count;

    float out_fifo[kFifoCap];
    uint32_t out_read;
    uint32_t out_write;
    uint32_t out_count;

    /* FFT 临时工作区 */
    float work_l[ACP_DSP_FFT_N];
    float work_r[ACP_DSP_FFT_N];
    float re_l[ACP_DSP_FFT_HALF];
    float im_l[ACP_DSP_FFT_HALF];
    float re_r[ACP_DSP_FFT_HALF];
    float im_r[ACP_DSP_FFT_HALF];
    float re_out[ACP_DSP_FFT_HALF];
    float im_out[ACP_DSP_FFT_HALF];

    /* GSC 复数自适应权重 W[k] (Y_gsc = Y0 - conj(W)*U) */
    float w_re[ACP_DSP_BINS];
    float w_im[ACP_DSP_BINS];
    float u_pow[ACP_DSP_BINS];      /* 平滑阻塞参考功率 |U|^2 */

    /* 双麦自谱/互谱平滑估计（用于复相干 Gamma_LR） */
    float p_ll[ACP_DSP_BINS];
    float p_rr[ACP_DSP_BINS];
    float p_lr_re[ACP_DSP_BINS];
    float p_lr_im[ACP_DSP_BINS];

    /* 双窗 MCRA-2 底噪估计状态 */
    float    s_smooth[ACP_DSP_BINS];    /* 时频平滑功率谱 S(m,k) */
    float    s_min_cur[ACP_DSP_BINS];   /* 当前子窗最小值 */
    float    s_min_prev[ACP_DSP_BINS];  /* 上一子窗最小值 */
    float    noise_psd[ACP_DSP_BINS];   /* 递归噪声功率谱 N_hat(m,k) */
    float    spp[ACP_DSP_BINS];         /* 平滑语音存在概率 p(m,k) */
    float    prev_clean_pow[ACP_DSP_BINS]; /* Decision-Directed 上一帧干净语音功率 */
    float    prev_gain[ACP_DSP_BINS];   /* 帧间平滑谱增益 */
    uint32_t min_win_cnt;
    uint32_t init_frames;
    bool     noise_inited;

    /* 宽带 VAD / AGC / Expander / 逐样本斜坡状态 */
    float    speech_env;
    float    agc_gain;
    float    expander_gain;
    float    prev_total_gain;
    bool     vad_open;
    uint32_t vad_hold;

    AcpDspTelemetry telem;
};

static inline float clampf_val(float x, float lo, float hi)
{
    if (x < lo) return lo;
    if (x > hi) return hi;
    return x;
}

static inline float soft_clip(float x, float knee)
{
    if (!(x == x)) return 0.0f; /* NaN 防护 */
    float mag = fabsf(x);
    if (mag <= knee) return x;
    float sign = (x < 0.0f) ? -1.0f : 1.0f;
    float span = 1.0f - knee;
    if (span < 1e-4f) return sign;
    return sign * (knee + span * tanhf((mag - knee) / span));
}

void acp_dsp_default_config(AcpDspConfig *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->mode               = ACP_DSP_MODE_BEAM_NS;
    cfg->swap_lr            = true;     /* Phase 0 实测：硬件 L/R 物理反接 */
    cfg->init_gain_r        = 0.954f;   /* Phase 0 实测：正前 L/R = -0.41 dB */
    cfg->hpf_hz             = 170.0f;   /* HP OMEN 麦克风 100–250 Hz 腔体共鸣重，170 Hz 去闷 */
    cfg->presence_db        = 7.0f;     /* 补偿 HP OMEN MEMS 3.5 kHz 物理滚降（仅语音段生效） */
    cfg->gsc_mu             = 0.16f;
    cfg->gsc_leak           = 0.002f;
    cfg->gsc_wmax           = 4.0f;     /* 2.8 cm 阵列 1–2 kHz 最优对消权重约 3–5 */
    cfg->spatial_floor      = 0.55f;    /* 温和空间后置滤波（最多 -5 dB，仅压低 SNR 干扰，不伤辅音） */
    cfg->spectral_floor     = 0.12f;    /* 频谱总增益下限 ~-18.4 dB，干净且无音乐噪声 */
    cfg->wiener_beta        = 1.35f;    /* 低中频去噪强度（2 kHz 以上自动放轻保辅音清晰） */
    cfg->agc_target_rms     = 0.140f;   /* 说话段稳定清晰，不突兀不削波 */
    cfg->agc_min_gain       = 1.5f;
    cfg->agc_max_gain       = 18.0f;
    cfg->noise_gain_ceiling = 0.032f;   /* 稳态噪声放大后不超过 -30 dBFS */
    cfg->expander_floor     = 0.05f;    /* 静音期 -26 dB，叠加频域 -18 dB 实现极静底噪 */
    cfg->soft_knee          = 0.78f;
}

static void init_hpf_coeffs(AcpDspState *st)
{
    double hz = (st->cfg.hpf_hz > 20.0f && st->cfg.hpf_hz < 500.0f) ? (double)st->cfg.hpf_hz : 110.0;
    double w0 = kTwoPi * hz / (double)ACP_DSP_SAMPLE_RATE;
    double cw = cos(w0), sw = sin(w0);
    double alpha = sw / (2.0 * 0.7071067811865476);
    double a0 = 1.0 + alpha;
    st->hp_b0 = (1.0 + cw) * 0.5 / a0;
    st->hp_b1 = -(1.0 + cw) / a0;
    st->hp_b2 = st->hp_b0;
    st->hp_a1 = -2.0 * cw / a0;
    st->hp_a2 = (1.0 - alpha) / a0;
}

static void init_tables(AcpDspState *st)
{
    /* sqrt(Hann) 窗：分析窗 * 综合窗 = Hann，50% 重叠精确恒为 1.0 */
    for (int i = 0; i < ACP_DSP_FFT_N; i++) {
        double h = 0.5 * (1.0 - cos(kTwoPi * (double)i / (double)ACP_DSP_FFT_N));
        st->win[i] = (float)sqrt(h);
    }

    const float df = (float)ACP_DSP_SAMPLE_RATE / (float)ACP_DSP_FFT_N; /* 93.75 Hz */
    const float pres_lin = powf(10.0f, st->cfg.presence_db / 20.0f);

    for (int k = 0; k < ACP_DSP_BINS; k++) {
        float f = (float)k * df;

        /* 频域清晰度提升曲线：覆盖 2.2–6.5 kHz 辅音区（中心 3.6 kHz，sigma 1.8 kHz），
         * 补偿笔记本 MEMS 麦克风高频滚降，解决"闷/糊"感。 */
        float d = (f - 3600.0f) / 1800.0f;
        float bell = expf(-0.5f * d * d);
        st->presence_curve[k] = 1.0f + (pres_lin - 1.0f) * bell;

        /* GSC 权重上限随频率变化：
         * < 150 Hz 关掉（间距太小、U 几乎只有自噪）；
         * 150–6500 Hz 启用（覆盖实测 01_fan 高相干区间与侧向声源）；
         * > 6500 Hz 渐隐防空间混叠。 */
        if (f < 150.0f || f > 7200.0f) {
            st->gsc_wmax_bin[k] = 0.0f;
        } else if (f < 350.0f) {
            st->gsc_wmax_bin[k] = st->cfg.gsc_wmax * 0.5f * ((f - 150.0f) / 200.0f);
        } else if (f > 5500.0f) {
            st->gsc_wmax_bin[k] = st->cfg.gsc_wmax * ((7200.0f - f) / 1700.0f);
        } else {
            st->gsc_wmax_bin[k] = st->cfg.gsc_wmax;
        }

        /* 空间相干后置滤波启用权重：
         * Phase 0 实测：800 Hz 以上风扇/侧向 Re{Gamma} 开始显著低于正前人声，
         * 2k–8k Hz 差距达 +0.55 vs -0.35；600 Hz 以下平滑置 0（不误伤低频）。 */
        if (f <= 600.0f) {
            st->spatial_weight[k] = 0.0f;
        } else if (f < 1600.0f) {
            st->spatial_weight[k] = (f - 600.0f) / 1000.0f;
        } else if (f <= 8500.0f) {
            st->spatial_weight[k] = 1.0f;
        } else if (f < 11000.0f) {
            st->spatial_weight[k] = (11000.0f - f) / 2500.0f;
        } else {
            st->spatial_weight[k] = 0.0f;
        }
    }
}

AcpDspState *acp_dsp_create(const AcpDspConfig *cfg)
{
    AcpDspState *st = (AcpDspState *)calloc(1, sizeof(AcpDspState));
    if (!st) return NULL;

    if (cfg) {
        st->cfg = *cfg;
    } else {
        acp_dsp_default_config(&st->cfg);
    }

    st->fft = vDSP_create_fftsetup(ACP_DSP_FFT_LOG2, kFFTRadix2);
    if (!st->fft) {
        free(st);
        return NULL;
    }

    init_hpf_coeffs(st);
    init_tables(st);
    acp_dsp_reset(st);
    return st;
}

void acp_dsp_destroy(AcpDspState *st)
{
    if (!st) return;
    if (st->fft) vDSP_destroy_fftsetup(st->fft);
    free(st);
}

void acp_dsp_set_mode(AcpDspState *st, AcpDspMode mode)
{
    if (!st) return;
    st->cfg.mode = mode;
}

void acp_dsp_reset(AcpDspState *st)
{
    if (!st) return;

    for (int ch = 0; ch < 2; ch++) {
        st->dc_primed[ch] = false;
        st->dc_x1[ch] = 0.0;
        st->dc_y1[ch] = 0.0;
        st->hp_z1[ch] = 0.0;
        st->hp_z2[ch] = 0.0;
    }

    st->cal_gain_r = clampf_val(st->cfg.init_gain_r, 0.70f, 1.45f);

    memset(st->in_prev_l, 0, sizeof(st->in_prev_l));
    memset(st->in_prev_r, 0, sizeof(st->in_prev_r));
    memset(st->ola_prev,  0, sizeof(st->ola_prev));
    st->in_count  = 0;
    st->out_read  = 0;
    st->out_write = 0;
    st->out_count = 0;

    /* 预置 256 帧零样本到输出 FIFO，保证首次回调不欠载，延迟恒定为 ACP_DSP_HOP */
    for (uint32_t i = 0; i < ACP_DSP_HOP; i++) {
        st->out_fifo[st->out_write] = 0.0f;
        st->out_write = (st->out_write + 1) % kFifoCap;
        st->out_count++;
    }

    memset(st->w_re, 0, sizeof(st->w_re));
    memset(st->w_im, 0, sizeof(st->w_im));
    memset(st->u_pow, 0, sizeof(st->u_pow));
    memset(st->p_ll, 0, sizeof(st->p_ll));
    memset(st->p_rr, 0, sizeof(st->p_rr));
    memset(st->p_lr_re, 0, sizeof(st->p_lr_re));
    memset(st->p_lr_im, 0, sizeof(st->p_lr_im));

    for (int k = 0; k < ACP_DSP_BINS; k++) {
        st->s_smooth[k]       = 1.0e-7f;
        st->s_min_cur[k]      = 1.0e-7f;
        st->s_min_prev[k]     = 1.0e-7f;
        st->noise_psd[k]      = 1.0e-7f;
        st->spp[k]            = 0.0f;
        st->prev_clean_pow[k] = 0.0f;
        st->prev_gain[k]      = 1.0f;
    }
    st->min_win_cnt  = 0;
    st->init_frames  = 0;
    st->noise_inited = false;

    st->speech_env      = 0.055f;   /* 初始按中等偏大声估算，防开头第一字过响后突然回落 */
    st->agc_gain        = 2.6f;
    st->expander_gain   = st->cfg.expander_floor;
    st->prev_total_gain = 0.0f;
    st->vad_open        = false;
    st->vad_hold        = 0;

    memset(&st->telem, 0, sizeof(st->telem));
    st->telem.cal_gain_r    = st->cal_gain_r;
    st->telem.agc_gain      = st->agc_gain;
    st->telem.expander_gain = st->expander_gain;
}

/* 前端时域预处理：DC 阻断（首帧预热）→ 110 Hz 二阶 Butterworth HPF */
static inline float preprocess_sample(AcpDspState *st, int ch, int32_t raw)
{
    double x = (double)raw * kS32Scale;
    if (!st->dc_primed[ch]) {
        st->dc_x1[ch] = x;
        st->dc_y1[ch] = 0.0;
        st->hp_z1[ch] = 0.0;
        st->hp_z2[ch] = 0.0;
        st->dc_primed[ch] = true;
        return 0.0f;
    }

    /* 一阶 DC 阻断：极点 0.9995 (3.8 Hz)，用 double 彻底消去 -0.43 FS 偏置 */
    double dc_y = x - st->dc_x1[ch] + 0.9995 * st->dc_y1[ch];
    if (dc_y > -1e-24 && dc_y < 1e-24) dc_y = 0.0;
    st->dc_x1[ch] = x;
    st->dc_y1[ch] = dc_y;

    /* 二阶高通（Direct Form II Transposed） */
    double y = st->hp_b0 * dc_y + st->hp_z1[ch];
    st->hp_z1[ch] = st->hp_b1 * dc_y - st->hp_a1 * y + st->hp_z2[ch];
    st->hp_z2[ch] = st->hp_b2 * dc_y - st->hp_a2 * y;
    return (float)y;
}

/* 推进一帧 256-hop STFT（512 点分析 → 波束成形 → MCRA-2 → Wiener → iSTFT OLA → 写 out_fifo） */
static void process_stft_frame(AcpDspState *st, const float *hop_l, const float *hop_r,
                               bool freeze_noise)
{
    /* 1. 拼 512 点加窗帧：[prev 256, curr 256] */
    for (int i = 0; i < ACP_DSP_HOP; i++) {
        st->work_l[i]               = st->in_prev_l[i] * st->win[i];
        st->work_r[i]               = st->in_prev_r[i] * st->win[i];
        st->work_l[i + ACP_DSP_HOP] = hop_l[i] * st->win[i + ACP_DSP_HOP];
        st->work_r[i + ACP_DSP_HOP] = hop_r[i] * st->win[i + ACP_DSP_HOP];
    }
    memcpy(st->in_prev_l, hop_l, ACP_DSP_HOP * sizeof(float));
    memcpy(st->in_prev_r, hop_r, ACP_DSP_HOP * sizeof(float));

    DSPSplitComplex sc_l = { st->re_l, st->im_l };
    DSPSplitComplex sc_r = { st->re_r, st->im_r };
    vDSP_ctoz((const DSPComplex *)st->work_l, 2, &sc_l, 1, ACP_DSP_FFT_HALF);
    vDSP_ctoz((const DSPComplex *)st->work_r, 2, &sc_r, 1, ACP_DSP_FFT_HALF);
    vDSP_fft_zrip(st->fft, &sc_l, 1, ACP_DSP_FFT_LOG2, kFFTDirection_Forward);
    vDSP_fft_zrip(st->fft, &sc_r, 1, ACP_DSP_FFT_LOG2, kFFTDirection_Forward);

    /* 还原标准实数 FFT 频谱（vDSP_fft_zrip 前向放大 2x，这里乘 0.5 归一化） */
    float xl_re[ACP_DSP_BINS], xl_im[ACP_DSP_BINS];
    float xr_re[ACP_DSP_BINS], xr_im[ACP_DSP_BINS];
    const float g_r = st->cal_gain_r;

    xl_re[0] = 0.5f * st->re_l[0];
    xl_im[0] = 0.0f;
    xr_re[0] = 0.5f * st->re_r[0] * g_r;
    xr_im[0] = 0.0f;

    xl_re[ACP_DSP_FFT_HALF] = 0.5f * st->im_l[0];
    xl_im[ACP_DSP_FFT_HALF] = 0.0f;
    xr_re[ACP_DSP_FFT_HALF] = 0.5f * st->im_r[0] * g_r;
    xr_im[ACP_DSP_FFT_HALF] = 0.0f;

    for (int k = 1; k < ACP_DSP_FFT_HALF; k++) {
        xl_re[k] = 0.5f * st->re_l[k];
        xl_im[k] = 0.5f * st->im_l[k];
        xr_re[k] = 0.5f * st->re_r[k] * g_r;
        xr_im[k] = 0.5f * st->im_r[k] * g_r;
    }

    const bool use_beam = (st->cfg.mode == ACP_DSP_MODE_BEAM_NS);

    /* 2. 双麦自谱/互谱 + 复相干 + 宽边 Y0 / 阻塞 U / GSC 抵消 */
    float y_re[ACP_DSP_BINS], y_im[ACP_DSP_BINS];
    float y_pow[ACP_DSP_BINS];
    float coh_re_bin[ACP_DSP_BINS];
    float u_re_arr[ACP_DSP_BINS], u_im_arr[ACP_DSP_BINS];
    float y0_pow_arr[ACP_DSP_BINS];
    const float alpha_c = 0.80f; /* ~24 ms 相干平滑 */

    double mid_coh_sum = 0.0;
    int mid_coh_cnt = 0;
    double hi_coh_sum = 0.0;
    int hi_coh_cnt = 0;

    for (int k = 0; k < ACP_DSP_BINS; k++) {
        float al = xl_re[k], bl = xl_im[k];
        float ar = xr_re[k], br = xr_im[k];

        float pll = al * al + bl * bl;
        float prr = ar * ar + br * br;
        float plr_re = al * ar + bl * br;
        float plr_im = bl * ar - al * br;

        st->p_ll[k]    = alpha_c * st->p_ll[k]    + (1.0f - alpha_c) * pll;
        st->p_rr[k]    = alpha_c * st->p_rr[k]    + (1.0f - alpha_c) * prr;
        st->p_lr_re[k] = alpha_c * st->p_lr_re[k] + (1.0f - alpha_c) * plr_re;
        st->p_lr_im[k] = alpha_c * st->p_lr_im[k] + (1.0f - alpha_c) * plr_im;

        float denom = sqrtf(st->p_ll[k] * st->p_rr[k]) + kEps;
        float cre = clampf_val(st->p_lr_re[k] / denom, -1.0f, 1.0f);
        coh_re_bin[k] = cre;
        if (k >= 11 && k <= 43) { /* ~1.0–4.0 kHz */
            mid_coh_sum += cre;
            mid_coh_cnt++;
        }
        if (k >= 21 && k <= 64) { /* ~2.0–6.0 kHz: Phase 0 实测正前 +0.55 vs 风扇/侧向 -0.10 */
            hi_coh_sum += cre;
            hi_coh_cnt++;
        }

        /* 宽边主波束 Y0 与阻塞矩阵 U */
        float y0_r = 0.5f * (al + ar);
        float y0_i = 0.5f * (bl + br);
        float u_r  = 0.5f * (al - ar);
        float u_i  = 0.5f * (bl - br);
        u_re_arr[k] = u_r;
        u_im_arr[k] = u_i;
        y0_pow_arr[k] = y0_r * y0_r + y0_i * y0_i;

        if (use_beam && st->gsc_wmax_bin[k] > 0.0f) {
            /* Y_gsc = Y0 - conj(W) * U = Y0 - (wr - j*wi)(ur + j*ui) */
            float wr = st->w_re[k], wi = st->w_im[k];
            float sub_r = wr * u_r + wi * u_i;
            float sub_i = wr * u_i - wi * u_r;
            y_re[k] = y0_r - sub_r;
            y_im[k] = y0_i - sub_i;
        } else {
            y_re[k] = y0_r;
            y_im[k] = y0_i;
        }
        y_pow[k] = y_re[k] * y_re[k] + y_im[k] * y_im[k];
    }

        /* 3. 双窗 MCRA-2 稳健底噪估计 + 谐波/宽边持续单音保护
     * 物理区分：
     *   - 持续元音/单音（"啊——"/哼唱）：300–3500 Hz 能量集中在少数谐波峰（峰值/均值比 crest 高），
     *     且在主能量频点上双麦高度同相（coh_re > 0.78，|Y0|^2 >> |U|^2）；
     *   - 笔记本风扇/空调：宽带平坦谱（crest 低），且 2–6 kHz 相干度低或反相。
     * 检测到正前持续单音时，冻结双窗翻转与噪声谱更新，彻底杜绝发长音 >1.5 s 被当底噪吃掉。 */
    float s_freq[ACP_DSP_BINS];
    s_freq[0] = 0.75f * y_pow[0] + 0.25f * y_pow[1];
    for (int k = 1; k < ACP_DSP_BINS - 1; k++) {
        s_freq[k] = 0.25f * y_pow[k - 1] + 0.50f * y_pow[k] + 0.25f * y_pow[k + 1];
    }
    s_freq[ACP_DSP_BINS - 1] = 0.25f * y_pow[ACP_DSP_BINS - 2] + 0.75f * y_pow[ACP_DSP_BINS - 1];

    /* 计算 280–3600 Hz 语音带谐波峰度（crest）、低频/高频能量比与宽边一致性：
     *   - 笔记本风扇 (01_fan)：宽带平坦，2.5–8 kHz 噪声与 180–1500 Hz 几乎等响 (low/hi ≈ 0.8)，且 hi_coh ≈ -0.08；
     *   - 持续元音/哼唱 ("啊——"/"嗯——")：低中频谐波远强于高频嘶声 (low/hi > 5)，crest > 5，且主峰双麦同相；
     *   - 持续清擦音 ("嘶——")：2–6 kHz 宽边相干 hi_coh > 0.35（远高于风扇的 -0.08）。 */
    float v_mean = 0.0f, v_max = 0.0f;
    float v_noise_sum = 0.0f, v_sig_sum = 0.0f;
    float e_low_mid = 0.0f, e_hi_hiss = 0.0f;
    int   v_max_k = 3;
    for (int k = 2; k <= 85; k++) {
        float p = y_pow[k];
        if (k >= 2 && k <= 20)  e_low_mid += p;  /* ~188 – 1875 Hz（元音基频与第一/二共振峰） */
        if (k >= 32 && k <= 85) e_hi_hiss += p;  /* ~3000 – 8000 Hz（风扇宽带高频嘶声区） */
        if (k >= 3 && k <= 38) {
            v_sig_sum   += p;
            v_noise_sum += st->noise_psd[k];
            if (p > v_max) { v_max = p; v_max_k = k; }
        }
    }
    v_mean = v_sig_sum / 36.0f;
    float voice_crest = v_max / (v_mean + kEps);
    float low_hi_ratio = e_low_mid / (e_hi_hiss + kEps);
    float peak_coh    = coh_re_bin[v_max_k];
    float peak_y0u    = y0_pow_arr[v_max_k] / (u_re_arr[v_max_k] * u_re_arr[v_max_k]
                                             + u_im_arr[v_max_k] * u_im_arr[v_max_k] + kEps);
    float hi_coh_pre  = (hi_coh_cnt > 0) ? (float)(hi_coh_sum / hi_coh_cnt) : 0.0f;
    float pre_snr_lin = (v_sig_sum + kEps) / (v_noise_sum + kEps);

    /* (1) 正前持续元音/谐波长音：已处于语音态（或信噪比>8 dB 且 2–6 kHz 非反相风扇）+ 谐波峰锐利 + 低中频强于高频嘶声 + 主峰同相
     * (2) 正前持续宽带/擦音长音：2–6 kHz 高度宽边同相 (hi_coh > 0.35) + 明显高于底噪 */
    bool tonal_vowel = (st->vad_open || (pre_snr_lin > 6.0f && hi_coh_pre > 0.05f))
                    && (pre_snr_lin > 2.5f) && (voice_crest > 5.0f) && (low_hi_ratio > 5.0f)
                    && (!use_beam || (peak_coh > 0.78f && peak_y0u > 6.0f));
    bool broadside_hi = use_beam && (pre_snr_lin > 3.5f) && (hi_coh_pre > 0.35f);
    bool is_tonal_voice = st->noise_inited && (tonal_vowel || broadside_hi);

    if (!freeze_noise) {
        if (!st->noise_inited) {
            /* 冷启动前 24 帧 (~128 ms)：稳健平均初始化，但剔除突发大脉冲（>4× 当前估计） */
            st->init_frames++;
            float a = 1.0f / (float)st->init_frames;
            for (int k = 0; k < ACP_DSP_BINS; k++) {
                float p = (s_freq[k] > 1e-11f) ? s_freq[k] : 1e-11f;
                if (st->init_frames == 1) {
                    st->s_smooth[k]   = p;
                    st->s_min_cur[k]  = p;
                    st->s_min_prev[k] = p;
                    st->noise_psd[k]  = p;
                } else {
                    float capped = (p > 4.0f * st->noise_psd[k]) ? (4.0f * st->noise_psd[k]) : p;
                    st->s_smooth[k]   += a * (capped - st->s_smooth[k]);
                    st->noise_psd[k]  += a * (capped - st->noise_psd[k]);
                    st->s_min_cur[k]   = st->noise_psd[k];
                    st->s_min_prev[k]  = st->noise_psd[k];
                }
            }
            if (st->init_frames >= kInitNoiseFrames) {
                st->noise_inited = true;
                st->min_win_cnt = 0;
            }
        } else {
            /* 稳态双窗 MCRA-2 + 强语音/持续单音精确冻结 */
            const float alpha_s = 0.75f;
            const float b_min   = 1.55f;
            const float alpha_p = 0.20f;
            const float alpha_d = 0.85f;
            const float mid_coh_now = (mid_coh_cnt > 0) ? (float)(mid_coh_sum / mid_coh_cnt) : 0.0f;

            /* 持续发单音时暂停双窗计数推进，避免 1.5 s 后把持续元音翻进 s_min 当成新底噪 */
            bool flip = false;
            if (!is_tonal_voice) {
                st->min_win_cnt++;
                if (st->min_win_cnt >= kMinWinFrames) {
                    st->min_win_cnt = 0;
                    flip = true;
                }
            }

            for (int k = 0; k < ACP_DSP_BINS; k++) {
                float s = alpha_s * st->s_smooth[k] + (1.0f - alpha_s) * s_freq[k];
                if (s < 1e-12f) s = 1e-12f;
                st->s_smooth[k] = s;

                if (!is_tonal_voice) {
                    if (flip) {
                        st->s_min_prev[k] = st->s_min_cur[k];
                        st->s_min_cur[k]  = s;
                    } else if (s < st->s_min_cur[k]) {
                        st->s_min_cur[k] = s;
                    }
                } else if (s < st->s_min_cur[k]) {
                    /* 持续发声期间，非谐波谷值若更低仍允许向下校准 */
                    st->s_min_cur[k] = s;
                }

                float s_min = (st->s_min_cur[k] < st->s_min_prev[k])
                            ? st->s_min_cur[k] : st->s_min_prev[k];
                float sr = s / (b_min * s_min + kEps);

                /* 频段自适应语音存在判据 + 双麦空间相干辅助 + 持续单音谐波识别 */
                float delta = (k <= 32) ? 2.4f : 3.2f;
                if (use_beam && st->spatial_weight[k] > 0.3f && coh_re_bin[k] < 0.28f) {
                    delta *= 1.9f; /* 风扇/侧向中高频低相干，不误判为语音 */
                }
                bool harmonic_bin = is_tonal_voice && (y_pow[k] > 1.8f * st->noise_psd[k]);
                float ind = (sr > delta || harmonic_bin) ? 1.0f : 0.0f;
                st->spp[k] = alpha_p * st->spp[k] + (1.0f - alpha_p) * ind;

                /* 高 SPP 或持续单音谐波频点精确冻结，绝不把长音学进底噪 */
                bool broadside_voice = is_tonal_voice || (use_beam && mid_coh_now > 0.45f && sr > 1.8f);
                if (harmonic_bin || st->spp[k] >= 0.65f || (broadside_voice && st->spp[k] >= 0.30f)) {
                    /* 精确冻结，零语音能量泄漏 */
                } else {
                    float ad_tilde = alpha_d + (1.0f - alpha_d) * st->spp[k];
                    float obs = y_pow[k];
                    float cap = st->noise_psd[k] * 3.5f;
                    if (obs > cap) obs = cap;
                    st->noise_psd[k] = ad_tilde * st->noise_psd[k] + (1.0f - ad_tilde) * obs;
                }

                /* 双窗最小值快速追踪风扇阶跃：仅在非正前语音/单音帧时上拉 */
                float min_floor = s_min * 0.92f;
                if (!broadside_voice && st->noise_psd[k] < min_floor) {
                    st->noise_psd[k] += 0.16f * (min_floor - st->noise_psd[k]);
                }
                if (st->noise_psd[k] < 1e-12f) st->noise_psd[k] = 1e-12f;
            }
        }
    }

    /* 4. 更新 GSC 自适应权重：严格只在非语音期（!vad_open 或极低 SPP）更新，
     * 绝不在说话期间对 2–6 kHz 语音辅音做自适应抵消（否则声音会发糊/发薄）。 */
    if (use_beam && !freeze_noise) {
        const float mu   = st->cfg.gsc_mu;
        const float leak = st->cfg.gsc_leak;
        for (int k = 0; k < ACP_DSP_BINS; k++) {
            float wmax = st->gsc_wmax_bin[k];
            if (wmax <= 0.0f) continue;

            float ur = u_re_arr[k], ui = u_im_arr[k];
            float up = ur * ur + ui * ui;
            st->u_pow[k] = 0.85f * st->u_pow[k] + 0.15f * up;

            /* 仅在纯噪声频点且非语音激活期更新，或在低中频(<1.5 kHz)强离轴干扰时微调 */
            bool is_noise_bin = (!st->vad_open && st->spp[k] < 0.25f);
            bool is_low_offaxis = (k < 16) && (st->spp[k] < 0.20f)
                               && (up > 0.20f * (y0_pow_arr[k] + kEps)) && (coh_re_bin[k] < 0.55f);

            float wr = st->w_re[k] * (1.0f - leak);
            float wi = st->w_im[k] * (1.0f - leak);

            if (is_noise_bin || is_low_offaxis) {
                float reg  = 0.02f * (st->p_ll[k] + st->p_rr[k]) + 1.0e-10f;
                float step = mu / (st->u_pow[k] + reg);
                float gr = ur * y_re[k] + ui * y_im[k];
                float gi = ui * y_re[k] - ur * y_im[k];
                wr += step * gr;
                wi += step * gi;
            }

            float norm = hypotf(wr, wi);
            if (norm > wmax) {
                float s = wmax / norm;
                wr *= s;
                wi *= s;
            }
            st->w_re[k] = wr;
            st->w_im[k] = wi;
        }
    }

    /* 5. 非对称 Decision-Directed 先验 SNR（快攻击保辅音字头、稳回落防音乐噪声）
     *    + 平方根 Wiener（比常规 Wiener 显著减少人声发闷/发糊）
     *    + 保护辅音的空间后置滤波 + 语音段 Presence */
    const float alpha_dd_atk = 0.55f; /* 攻击 ~9 ms：20–40 ms 辅音字头瞬间放行，不糊 */
    const float alpha_dd_rel = 0.90f; /* 回落 ~50 ms：平滑抑制音乐噪声闪烁 */
    const float g_floor      = st->cfg.spectral_floor;
    const float sp_floor     = st->cfg.spatial_floor;

    double voice_sig_e = 0.0, voice_noi_e = 0.0, total_noi_e = 0.0;
    double voice_spp_sum = 0.0;
    int voice_bins = 0;

    /* 语音带：bin 3..38 ≈ 281 Hz – 3562 Hz */
    const int k_vlo = 3, k_vhi = 38;

    for (int k = 0; k < ACP_DSP_BINS; k++) {
        float np = st->noise_psd[k] + kEps;
        float post_snr = y_pow[k] / np;
        float post_ex  = (post_snr > 1.0f) ? (post_snr - 1.0f) : 0.0f;
        float prev_xi  = st->prev_clean_pow[k] / np;
        float a_dd     = (post_ex > prev_xi) ? alpha_dd_atk : alpha_dd_rel;
        float prior_snr = a_dd * prev_xi + (1.0f - a_dd) * post_ex;
        if (prior_snr < 0.0f) prior_snr = 0.0f;

        /* 平方根 Wiener（幅度谱最优估计风格）：低中频 (<1.8 kHz) 正常压风扇，
         * 2 kHz 以上更轻，保留完整齿音与泛音清晰度 */
        float beta_k = (k < 20) ? (st->cfg.wiener_beta * 1.15f) : (st->cfg.wiener_beta * 0.50f);
        float g_spec = sqrtf(prior_snr / (prior_snr + beta_k + kEps));

        /* 空间相干后置滤波：只压制低先验 SNR 干扰频点，中/高 SNR 语音辅音直接放行 */
        float g_spat = 1.0f;
        if (use_beam && st->spatial_weight[k] > 0.0f && prior_snr < 2.5f) {
            float snr_blend = clampf_val(1.0f - prior_snr / 2.5f, 0.0f, 1.0f);
            float t = clampf_val((coh_re_bin[k] - 0.0f) / 0.35f, 0.0f, 1.0f);
            float target_sp = sp_floor + (1.0f - sp_floor) * t;
            g_spat = 1.0f - st->spatial_weight[k] * snr_blend * (1.0f - target_sp);
        }

        float g_raw = g_spec * g_spat;
        if (g_raw < g_floor) g_raw = g_floor;
        if (g_raw > 1.0f)    g_raw = 1.0f;

        /* 上升极快(0.82)让字头瞬间通透，下降温和(0.30)防闪烁 */
        float sm = (g_raw > st->prev_gain[k]) ? 0.82f : 0.30f;
        float g = st->prev_gain[k] + sm * (g_raw - st->prev_gain[k]);
        st->prev_gain[k] = g;

        st->prev_clean_pow[k] = g * g * y_pow[k];

        /* 频域清晰度提升（+7.0 dB @ 3.6 kHz）：语音活跃时完整生效，静音期退回 0 dB 不放大风扇 */
        float voice_mix = st->vad_open ? 1.0f : clampf_val((g - g_floor) / (1.0f - g_floor + kEps), 0.0f, 1.0f);
        float pres = 1.0f + (st->presence_curve[k] - 1.0f) * voice_mix;
        float g_final = g * pres;

        y_re[k] *= g_final;
        y_im[k] *= g_final;

        /* Parseval 能量统计（单边谱非 DC/Nyquist 乘 2，再除以 N * sum(win^2) ≈ 512*256） */
        float w_parseval = (k == 0 || k == ACP_DSP_FFT_HALF) ? 1.0f : 2.0f;
        total_noi_e += (double)(w_parseval * st->noise_psd[k]);
        if (k >= k_vlo && k <= k_vhi) {
            voice_sig_e += (double)(w_parseval * y_pow[k]);
            voice_noi_e += (double)(w_parseval * st->noise_psd[k]);
            voice_spp_sum += (double)st->spp[k];
            voice_bins++;
        }
    }

    /* 6. iSTFT + sqrt(Hann) OLA 合成 */
    DSPSplitComplex sc_out = { st->re_out, st->im_out };
    st->re_out[0] = y_re[0];
    st->im_out[0] = y_re[ACP_DSP_FFT_HALF];
    for (int k = 1; k < ACP_DSP_FFT_HALF; k++) {
        st->re_out[k] = y_re[k];
        st->im_out[k] = y_im[k];
    }
    vDSP_fft_zrip(st->fft, &sc_out, 1, ACP_DSP_FFT_LOG2, kFFTDirection_Inverse);
    vDSP_ztoc(&sc_out, 1, (DSPComplex *)st->work_l, 2, ACP_DSP_FFT_HALF);

    /* vDSP 正向(已×0.5) + 逆向(放大 N=512，实数半长共 256? 实测精确系数为 1/N) */
    const float inv_n = 1.0f / (float)ACP_DSP_FFT_N;
    float hop_out[ACP_DSP_HOP];
    double hop_ss = 0.0;
    for (int i = 0; i < ACP_DSP_HOP; i++) {
        float s = st->ola_prev[i] + st->work_l[i] * inv_n * st->win[i];
        hop_out[i] = s;
        hop_ss += (double)s * (double)s;
        st->ola_prev[i] = st->work_l[i + ACP_DSP_HOP] * inv_n * st->win[i + ACP_DSP_HOP];
    }
    float clean_rms = (float)sqrt(hop_ss / (double)ACP_DSP_HOP);

    /* 7. 语音带 VAD + 慢速通道增益校准 + 语音包络 AGC + 轻度扩展器 */
    /* 单边谱能量换算成时域均方：除以 (N * sum(win^2)) = 512 * 256 = 131072 */
    const double norm_parseval = (double)ACP_DSP_FFT_N * ((double)ACP_DSP_FFT_N * 0.5);
    float noise_rms = (float)sqrt(total_noi_e / norm_parseval);
    float snr_lin   = (float)((voice_sig_e + 1e-15) / (voice_noi_e + 1e-15));
    float snr_db    = 10.0f * log10f(snr_lin + 1e-9f);
    float avg_spp   = (voice_bins > 0) ? (float)(voice_spp_sum / voice_bins) : 0.0f;
    float mid_coh   = (mid_coh_cnt > 0) ? (float)(mid_coh_sum / mid_coh_cnt) : 0.0f;
    float hi_coh    = (hi_coh_cnt > 0)  ? (float)(hi_coh_sum / hi_coh_cnt)   : 0.0f;

    /* 迟滞语音带 VAD：开门 SNR > 5.0 dB 且 (SPP > 0.24 或 宽边持续谐波单音)；
     * 关门 SNR < 2.4 dB + 300 ms hangover，绝不切句尾或持续长音 */
    bool open_cond  = (snr_db > 5.0f) && (avg_spp > 0.24f || is_tonal_voice) && (clean_rms > 0.0015f);
    if (use_beam && !is_tonal_voice && hi_coh < 0.15f && snr_db < 13.0f) {
        open_cond = false; /* 2–6 kHz 低相干/反相（风扇阶跃或远场侧向噪声），不开门 */
    }
    bool stay_cond  = is_tonal_voice || (snr_db > 2.4f) || (avg_spp > 0.20f);
    if (use_beam && !is_tonal_voice && hi_coh < 0.05f && snr_db < 10.0f) {
        stay_cond = false;
    }

    if (!st->vad_open) {
        if (open_cond && !freeze_noise) {
            st->vad_open = true;
            st->vad_hold = kVadHoldFrames;
        }
    } else {
        if (stay_cond) {
            st->vad_hold = kVadHoldFrames;
        } else if (st->vad_hold > 0) {
            st->vad_hold--;
        } else {
            st->vad_open = false;
        }
    }

    /* 慢速通道增益均衡：仅在高置信宽边语音帧更新（tau ≈ 4 s） */
    if (!freeze_noise && st->vad_open && snr_db > 8.0f && mid_coh > 0.55f) {
        double el = 0.0, er = 0.0;
        for (int k = k_vlo; k <= k_vhi; k++) {
            el += (double)st->p_ll[k];
            er += (double)st->p_rr[k];
        }
        if (er > 1e-12 && el > 1e-12) {
            /* 注意 p_rr 已乘过当前 cal_gain_r^2，所以相对修正因子是 sqrt(el/er) */
            float corr = sqrtf((float)(el / er));
            float target_g = clampf_val(st->cal_gain_r * corr, 0.70f, 1.45f);
            float a_cal = 1.0f - expf(-kFrameDt / 4.0f);
            st->cal_gain_r += a_cal * (target_g - st->cal_gain_r);
        }
    }

    /* 语音包络 AGC：仅在语音激活期更新，遇到更响音节立刻跟上（防开头第一句突兀），
     * 静音期完全冻结（杜绝静音底噪爬升）。 */
    if (st->vad_open) {
        if (snr_db > 3.5f && clean_rms > st->speech_env) {
            st->speech_env = clean_rms;                    /* 瞬时跟上峰值，零开头过冲 */
        } else {
            float a_rel = 1.0f - expf(-kFrameDt / 5.5f);   /* 5.5 s 稳态慢回落，整句音量平稳 */
            st->speech_env += a_rel * (clean_rms - st->speech_env);
        }
        if (st->speech_env < 0.004f) st->speech_env = 0.004f;

        float desired = st->cfg.agc_target_rms / st->speech_env;
        desired = clampf_val(desired, st->cfg.agc_min_gain, st->cfg.agc_max_gain);
        float eff_noise = (noise_rms * st->cfg.spectral_floor > 1e-5f)
                        ? (noise_rms * st->cfg.spectral_floor) : 1e-5f;
        float gain_ceil = st->cfg.noise_gain_ceiling / eff_noise;
        if (desired > gain_ceil) desired = gain_ceil;
        if (desired < st->cfg.agc_min_gain) desired = st->cfg.agc_min_gain;

        float agc_tau = (desired < st->agc_gain) ? 0.015f : 0.70f;
        float a_agc   = 1.0f - expf(-kFrameDt / agc_tau);
        st->agc_gain += a_agc * (desired - st->agc_gain);
    }

    /* 静音扩展器：开门 12 ms 极速响应，关门 240 ms 自然淡出 */
    float exp_target = st->vad_open ? 1.0f : st->cfg.expander_floor;
    float exp_tau    = st->vad_open ? 0.012f : 0.240f;
    float a_exp      = 1.0f - expf(-kFrameDt / exp_tau);
    st->expander_gain += a_exp * (exp_target - st->expander_gain);

    /* 8. 逐样本线性斜坡增益平滑 + 写入输出 FIFO（彻底消除块边界拉链噪声） */
    float target_total = st->agc_gain * st->expander_gain;
    float g_start = st->prev_total_gain;
    float g_step  = (target_total - g_start) / (float)ACP_DSP_HOP;
    st->prev_total_gain = target_total;

    for (int i = 0; i < ACP_DSP_HOP; i++) {
        float g_s = g_start + g_step * (float)(i + 1);
        float y = soft_clip(hop_out[i] * g_s, st->cfg.soft_knee);
        if (st->out_count < kFifoCap) {
            st->out_fifo[st->out_write] = y;
            st->out_write = (st->out_write + 1) % kFifoCap;
            st->out_count++;
        }
    }

    /* 更新轻量遥测 */
    st->telem.noise_rms        = noise_rms;
    st->telem.speech_env       = st->speech_env;
    st->telem.agc_gain         = st->agc_gain;
    st->telem.expander_gain    = st->expander_gain;
    st->telem.cal_gain_r       = st->cal_gain_r;
    st->telem.speech_prob      = avg_spp;
    st->telem.coherence_mid    = mid_coh;
    st->telem.snr_db           = snr_db;
    st->telem.vad_active       = st->vad_open;
    st->telem.frames_processed++;
}

void acp_dsp_process_s32(AcpDspState *st,
                         const int32_t *in_s32_lr,
                         float *out_f32_lr,
                         uint32_t num_frames,
                         float master_gain,
                         bool freeze_noise)
{
    if (!st || !in_s32_lr || !out_f32_lr || num_frames == 0) return;

    const int ch_l = st->cfg.swap_lr ? 1 : 0;
    const int ch_r = st->cfg.swap_lr ? 0 : 1;

    /* RAW 调试直通模式：仅 DC 阻断 + 110 Hz HPF + 温和固定增益（保留立体声 L/R） */
    if (st->cfg.mode == ACP_DSP_MODE_RAW) {
        for (uint32_t i = 0; i < num_frames; i++) {
            float l = preprocess_sample(st, 0, in_s32_lr[i * 2 + ch_l]);
            float r = preprocess_sample(st, 1, in_s32_lr[i * 2 + ch_r]);
            out_f32_lr[i * 2 + 0] = soft_clip(l * 4.0f * master_gain, st->cfg.soft_knee);
            out_f32_lr[i * 2 + 1] = soft_clip(r * 4.0f * master_gain, st->cfg.soft_knee);
        }
        return;
    }

    /* 1. 预处理写入输入 FIFO，凑满 256 帧即推进一帧 STFT */
    for (uint32_t i = 0; i < num_frames; i++) {
        float l = preprocess_sample(st, 0, in_s32_lr[i * 2 + ch_l]);
        float r = preprocess_sample(st, 1, in_s32_lr[i * 2 + ch_r]);

        if (st->in_count < kFifoCap) {
            st->in_fifo_l[st->in_count] = l;
            st->in_fifo_r[st->in_count] = r;
            st->in_count++;
        }

        if (st->in_count >= ACP_DSP_HOP) {
            process_stft_frame(st, st->in_fifo_l, st->in_fifo_r, freeze_noise);
            uint32_t rem = st->in_count - ACP_DSP_HOP;
            if (rem > 0) {
                memmove(st->in_fifo_l, st->in_fifo_l + ACP_DSP_HOP, rem * sizeof(float));
                memmove(st->in_fifo_r, st->in_fifo_r + ACP_DSP_HOP, rem * sizeof(float));
            }
            st->in_count = rem;
        }
    }

    /* 2. 从输出 FIFO 取出 num_frames 帧，Dual-Mono 写入 L=R（兼顾 Siri 与所有 2ch 应用） */
    for (uint32_t i = 0; i < num_frames; i++) {
        float y = 0.0f;
        if (st->out_count > 0) {
            y = st->out_fifo[st->out_read];
            st->out_read = (st->out_read + 1) % kFifoCap;
            st->out_count--;
        }
        y = soft_clip(y * master_gain, st->cfg.soft_knee);
        out_f32_lr[i * 2 + 0] = y;
        out_f32_lr[i * 2 + 1] = y;
    }
}

void acp_dsp_get_telemetry(const AcpDspState *st, AcpDspTelemetry *out)
{
    if (!st || !out) return;
    *out = st->telem;
}
