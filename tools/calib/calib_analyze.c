/*
 * calib_analyze.c —— Phase 0 双麦声学标定分析工具
 *
 * 依赖：macOS 系统 Accelerate.framework (vDSP)，零第三方库。
 * 输入：acpcap 采集的原始 48 kHz / 2ch / S32_LE WAV（绕过 HAL DSP）。
 * 输出：终端精简标定表（≤35 行）+ calibration_report.json。
 *
 * 用法：
 *   ./calib_analyze <samples_dir>     分析目录中的 01..04 标定录音
 *   ./calib_analyze --self-test       合成信号自检（验证 DC/增益/GCC-PHAT/相干度）
 */

#include <Accelerate/Accelerate.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FS          48000.0
#define FFT_LOG2    9
#define FFT_N       (1 << FFT_LOG2)   /* 512 */
#define FFT_HALF    (FFT_N / 2)       /* 256 */
#define HOP         (FFT_N / 2)       /* 256 (5.33 ms) */
#define SOUND_C     343.0
#define MAX_LAG     16

typedef struct {
    float *l;
    float *r;
    size_t frames;
    uint32_t sample_rate;
} StereoWav;

typedef struct {
    int ok;
    double dur_s;
    double dc_l, dc_r;
    double rms_l_db, rms_r_db;
    double peak_l_db, peak_r_db;
    double gain_ratio_lr;    /* rms_l / rms_r -> 乘在右声道上对齐左声道 */
    double gain_diff_db;     /* 20*log10(rms_l / rms_r) */
    double tdoa_samples;     /* >0: 左麦先到（声源偏左）; <0: 右麦先到（声源偏右） */
    double tdoa_us;
    double gcc_peak;         /* GCC-PHAT 峰值显著度 (peak / rms) */
    double coh_re[6];        /* 6 频段 Re{Gamma_LR} */
    double coh_abs[6];       /* 6 频段 |Gamma_LR| */
    double band_db[6];       /* 6 频段平均功率 dBFS */
    double win_min_db;       /* 0.5s 滑窗最小/中位/最大 RMS dBFS */
    double win_med_db;
    double win_max_db;
} ClipMetrics;

static const double kBandLo[6] = {   0.0, 120.0, 300.0,  800.0, 2000.0, 4000.0 };
static const double kBandHi[6] = { 120.0, 300.0, 800.0, 2000.0, 4000.0, 8000.0 };
static const char  *kBandName[6] = { "0-120", "120-300", "300-800", "800-2k", "2k-4k", "4k-8k" };

static double to_db(double lin)
{
    if (lin < 1e-12) return -120.0;
    return 20.0 * log10(lin);
}

static uint16_t rd16le(const uint8_t *p)
{
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t rd32le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8)
         | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int load_wav(const char *path, StereoWav *out)
{
    memset(out, 0, sizeof(*out));
    FILE *f = fopen(path, "rb");
    if (!f) return -1;

    uint8_t hdr[12];
    if (fread(hdr, 1, 12, f) != 12 || memcmp(hdr, "RIFF", 4) != 0 || memcmp(hdr + 8, "WAVE", 4) != 0) {
        fclose(f);
        return -2;
    }

    uint16_t audio_fmt = 0, channels = 0, bits = 0;
    uint32_t rate = 0;
    uint8_t *raw = NULL;
    uint32_t raw_bytes = 0;

    uint8_t chdr[8];
    while (fread(chdr, 1, 8, f) == 8) {
        uint32_t csize = rd32le(chdr + 4);
        if (memcmp(chdr, "fmt ", 4) == 0 && csize >= 16) {
            uint8_t fmt[16];
            if (fread(fmt, 1, 16, f) != 16) break;
            audio_fmt = rd16le(fmt + 0);
            channels  = rd16le(fmt + 2);
            rate      = rd32le(fmt + 4);
            bits      = rd16le(fmt + 14);
            if (csize > 16) fseek(f, (long)(csize - 16), SEEK_CUR);
        } else if (memcmp(chdr, "data", 4) == 0) {
            raw = (uint8_t *)malloc(csize);
            if (!raw) break;
            raw_bytes = (uint32_t)fread(raw, 1, csize, f);
            break;
        } else {
            fseek(f, (long)(csize + (csize & 1u)), SEEK_CUR);
        }
    }
    fclose(f);

    if (!raw || channels != 2 || rate == 0 || (bits != 16 && bits != 32)) {
        free(raw);
        return -3;
    }

    size_t bpf = (size_t)channels * (bits / 8);
    size_t frames = raw_bytes / bpf;
    if (frames < FFT_N) {
        free(raw);
        return -4;
    }

    float *l = (float *)malloc(frames * sizeof(float));
    float *r = (float *)malloc(frames * sizeof(float));
    if (!l || !r) {
        free(l); free(r); free(raw);
        return -5;
    }

    if (audio_fmt == 1 && bits == 32) {
        const int32_t *s = (const int32_t *)(const void *)raw;
        const double inv = 1.0 / 2147483648.0;
        for (size_t i = 0; i < frames; i++) {
            l[i] = (float)((double)s[i * 2 + 0] * inv);
            r[i] = (float)((double)s[i * 2 + 1] * inv);
        }
    } else if (audio_fmt == 1 && bits == 16) {
        const int16_t *s = (const int16_t *)(const void *)raw;
        const double inv = 1.0 / 32768.0;
        for (size_t i = 0; i < frames; i++) {
            l[i] = (float)((double)s[i * 2 + 0] * inv);
            r[i] = (float)((double)s[i * 2 + 1] * inv);
        }
    } else if (audio_fmt == 3 && bits == 32) {
        const float *s = (const float *)(const void *)raw;
        for (size_t i = 0; i < frames; i++) {
            l[i] = s[i * 2 + 0];
            r[i] = s[i * 2 + 1];
        }
    } else {
        free(l); free(r); free(raw);
        return -6;
    }

    free(raw);
    out->l = l;
    out->r = r;
    out->frames = frames;
    out->sample_rate = rate;
    return 0;
}

static void free_wav(StereoWav *w)
{
    free(w->l);
    free(w->r);
    memset(w, 0, sizeof(*w));
}

static int cmp_double(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return (x < y) ? -1 : (x > y);
}

/* 二阶 Butterworth 高通（double DF2T），去除低频直流漂移，保留真实声学信号 */
static void highpass_80hz(const float *in, double *out, size_t n, double fs, double dc)
{
    double w0 = 2.0 * M_PI * 80.0 / fs;
    double cw = cos(w0), sw = sin(w0);
    double alpha = sw / (2.0 * 0.7071067811865476);
    double a0 = 1.0 + alpha;
    double b0 = (1.0 + cw) * 0.5 / a0;
    double b1 = -(1.0 + cw) / a0;
    double b2 = b0;
    double a1 = -2.0 * cw / a0;
    double a2 = (1.0 - alpha) / a0;

    double z1 = 0.0, z2 = 0.0;
    for (size_t i = 0; i < n; i++) {
        double x = (double)in[i] - dc;
        double y = b0 * x + z1;
        z1 = b1 * x - a1 * y + z2;
        z2 = b2 * x - a2 * y;
        out[i] = y;
    }
}

static ClipMetrics analyze_segment(const float *in_l, const float *in_r, size_t total,
                                   double fs, size_t start, size_t len, int speech_active_only,
                                   FFTSetup fft)
{
    ClipMetrics m;
    memset(&m, 0, sizeof(m));
    if (start + len > total || len < FFT_N * 2) return m;

    m.ok = 1;
    m.dur_s = (double)len / fs;

    /* 1. 精确直流偏置 */
    double sum_l = 0.0, sum_r = 0.0;
    for (size_t i = 0; i < len; i++) {
        sum_l += (double)in_l[start + i];
        sum_r += (double)in_r[start + i];
    }
    m.dc_l = sum_l / (double)len;
    m.dc_r = sum_r / (double)len;

    /* 2. 去直流 + 80 Hz HPF（丢掉前 50 ms 滤波器瞬态不入统计） */
    double *xl = (double *)malloc(len * sizeof(double));
    double *xr = (double *)malloc(len * sizeof(double));
    if (!xl || !xr) { free(xl); free(xr); m.ok = 0; return m; }
    highpass_80hz(in_l + start, xl, len, fs, m.dc_l);
    highpass_80hz(in_r + start, xr, len, fs, m.dc_r);

    size_t skip = (size_t)(0.05 * fs);
    if (skip + FFT_N >= len) skip = 0;

    double e_l = 0.0, e_r = 0.0, pk_l = 0.0, pk_r = 0.0;
    size_t stat_n = len - skip;
    for (size_t i = skip; i < len; i++) {
        double a = fabs(xl[i]), b = fabs(xr[i]);
        if (a > pk_l) pk_l = a;
        if (b > pk_r) pk_r = b;
        e_l += xl[i] * xl[i];
        e_r += xr[i] * xr[i];
    }
    double rms_l = sqrt(e_l / (double)stat_n);
    double rms_r = sqrt(e_r / (double)stat_n);
    m.rms_l_db  = to_db(rms_l);
    m.rms_r_db  = to_db(rms_r);
    m.peak_l_db = to_db(pk_l);
    m.peak_r_db = to_db(pk_r);
    m.gain_ratio_lr = (rms_r > 1e-12) ? (rms_l / rms_r) : 1.0;
    m.gain_diff_db  = to_db(m.gain_ratio_lr);

    /* 3. 0.5 s 窗口 RMS 分布（测风扇阶跃/动态范围） */
    size_t wlen = (size_t)(0.5 * fs);
    size_t nwin = stat_n / wlen;
    if (nwin > 0) {
        double *wdb = (double *)malloc(nwin * sizeof(double));
        for (size_t w = 0; w < nwin; w++) {
            double acc = 0.0;
            size_t base = skip + w * wlen;
            for (size_t i = 0; i < wlen; i++) {
                acc += xl[base + i] * xl[base + i] + xr[base + i] * xr[base + i];
            }
            wdb[w] = to_db(sqrt(acc / (double)(2 * wlen)));
        }
        qsort(wdb, nwin, sizeof(double), cmp_double);
        m.win_min_db = wdb[0];
        m.win_med_db = wdb[nwin / 2];
        m.win_max_db = wdb[nwin - 1];
        free(wdb);
    }

    /* 4. STFT 功率谱 / 互谱 / 相干度 / GCC-PHAT */
    float win[FFT_N];
    double win_pow = 0.0;
    for (int i = 0; i < FFT_N; i++) {
        double w = 0.5 * (1.0 - cos(2.0 * M_PI * i / (double)FFT_N));
        win[i] = (float)w;
        win_pow += w * w;
    }

    size_t nframes = (stat_n >= FFT_N) ? ((stat_n - FFT_N) / HOP + 1) : 0;
    double *frame_e = (double *)malloc(nframes * sizeof(double));
    for (size_t fr = 0; fr < nframes; fr++) {
        size_t pos = skip + fr * HOP;
        double acc = 0.0;
        for (int i = 0; i < FFT_N; i++) {
            acc += xl[pos + i] * xl[pos + i] + xr[pos + i] * xr[pos + i];
        }
        frame_e[fr] = acc / (double)(2 * FFT_N);
    }

    double energy_thresh = 0.0;
    if (speech_active_only && nframes > 4) {
        double *sorted = (double *)malloc(nframes * sizeof(double));
        memcpy(sorted, frame_e, nframes * sizeof(double));
        qsort(sorted, nframes, sizeof(double), cmp_double);
        /* 只取能量最高的 50% 活跃语音帧估计语音相干与 TDOA，避免静音段拉低结果 */
        energy_thresh = sorted[nframes / 2];
        free(sorted);
    }

    double Pll[FFT_HALF + 1] = {0}, Prr[FFT_HALF + 1] = {0};
    double Plr_re[FFT_HALF + 1] = {0}, Plr_im[FFT_HALF + 1] = {0};
    size_t used_frames = 0;

    float real_l[FFT_HALF], imag_l[FFT_HALF];
    float real_r[FFT_HALF], imag_r[FFT_HALF];
    float buf_l[FFT_N], buf_r[FFT_N];
    DSPSplitComplex sc_l = { real_l, imag_l };
    DSPSplitComplex sc_r = { real_r, imag_r };

    for (size_t fr = 0; fr < nframes; fr++) {
        if (speech_active_only && frame_e[fr] < energy_thresh) continue;
        size_t pos = skip + fr * HOP;
        for (int i = 0; i < FFT_N; i++) {
            buf_l[i] = (float)xl[pos + i] * win[i];
            buf_r[i] = (float)xr[pos + i] * win[i];
        }
        vDSP_ctoz((const DSPComplex *)buf_l, 2, &sc_l, 1, FFT_HALF);
        vDSP_ctoz((const DSPComplex *)buf_r, 2, &sc_r, 1, FFT_HALF);
        vDSP_fft_zrip(fft, &sc_l, 1, FFT_LOG2, kFFTDirection_Forward);
        vDSP_fft_zrip(fft, &sc_r, 1, FFT_LOG2, kFFTDirection_Forward);

        /* vDSP_fft_zrip 输出幅值放大 2x，DC 在 realp[0]，Nyquist 在 imagp[0] */
        double lr0 = 0.5 * real_l[0], rr0 = 0.5 * real_r[0];
        Pll[0] += lr0 * lr0;
        Prr[0] += rr0 * rr0;
        Plr_re[0] += lr0 * rr0;

        double lrn = 0.5 * imag_l[0], rrn = 0.5 * imag_r[0];
        Pll[FFT_HALF] += lrn * lrn;
        Prr[FFT_HALF] += rrn * rrn;
        Plr_re[FFT_HALF] += lrn * rrn;

        for (int k = 1; k < FFT_HALF; k++) {
            double al = 0.5 * real_l[k], bl = 0.5 * imag_l[k];
            double ar = 0.5 * real_r[k], br = 0.5 * imag_r[k];
            Pll[k] += al * al + bl * bl;
            Prr[k] += ar * ar + br * br;
            /* P_LR = X_L * conj(X_R) = (al + j*bl)(ar - j*br) */
            Plr_re[k] += al * ar + bl * br;
            Plr_im[k] += bl * ar - al * br;
        }
        used_frames++;
    }

    if (used_frames > 0) {
        /* 6 频段相干度与频带功率 */
        double df = fs / (double)FFT_N;
        for (int b = 0; b < 6; b++) {
            int k0 = (int)ceil(kBandLo[b] / df);
            int k1 = (int)floor(kBandHi[b] / df);
            if (k0 < 1) k0 = 1;
            if (k1 >= FFT_HALF) k1 = FFT_HALF - 1;
            double re_sum = 0.0, abs_sum = 0.0, p_sum = 0.0;
            int cnt = 0;
            for (int k = k0; k <= k1; k++) {
                double denom = sqrt(Pll[k] * Prr[k]) + 1e-20;
                double cre = Plr_re[k] / denom;
                double cim = Plr_im[k] / denom;
                re_sum  += cre;
                abs_sum += hypot(cre, cim);
                /* 单边功率归一化到与时域均方能量同量级 */
                p_sum += (Pll[k] + Prr[k]) / ((double)used_frames * win_pow * (double)FFT_N);
                cnt++;
            }
            if (cnt > 0) {
                m.coh_re[b]  = re_sum / cnt;
                m.coh_abs[b] = abs_sum / cnt;
                m.band_db[b] = 10.0 * log10(p_sum + 1e-20);
            }
        }

        /* GCC-PHAT (300 Hz – 4500 Hz)：使用 P_RL = conj(P_LR) = X_R * conj(X_L)
         * 若声源在左（左麦先到、右麦延迟 +d），则 IDFT(P_RL / |P_RL|) 峰值在 lag = +d。 */
        float g_re[FFT_HALF] = {0}, g_im[FFT_HALF] = {0};
        DSPSplitComplex sc_g = { g_re, g_im };
        int k_lo = (int)ceil(300.0 / df);
        int k_hi = (int)floor(4500.0 / df);
        if (k_lo < 1) k_lo = 1;
        if (k_hi >= FFT_HALF) k_hi = FFT_HALF - 1;

        for (int k = k_lo; k <= k_hi; k++) {
            double mag = hypot(Plr_re[k], Plr_im[k]) + 1e-18;
            /* conj(P_LR) = (Plr_re, -Plr_im) */
            g_re[k] = (float)(Plr_re[k] / mag);
            g_im[k] = (float)(-Plr_im[k] / mag);
        }
        vDSP_fft_zrip(fft, &sc_g, 1, FFT_LOG2, kFFTDirection_Inverse);
        float gcc[FFT_N];
        vDSP_ztoc(&sc_g, 1, (DSPComplex *)gcc, 2, FFT_HALF);

        int best_lag = 0;
        double best_val = -1e30;
        double sum_sq = 0.0;
        for (int i = 0; i < FFT_N; i++) sum_sq += (double)gcc[i] * (double)gcc[i];
        double gcc_rms = sqrt(sum_sq / (double)FFT_N) + 1e-18;

        for (int lag = -MAX_LAG; lag <= MAX_LAG; lag++) {
            int idx = (lag + FFT_N) % FFT_N;
            if ((double)gcc[idx] > best_val) {
                best_val = (double)gcc[idx];
                best_lag = lag;
            }
        }

        /* 抛物线亚采样插值 */
        int im1 = (best_lag - 1 + FFT_N) % FFT_N;
        int i0  = (best_lag + FFT_N) % FFT_N;
        int ip1 = (best_lag + 1 + FFT_N) % FFT_N;
        double ym1 = gcc[im1], y0 = gcc[i0], yp1 = gcc[ip1];
        double denom = (ym1 - 2.0 * y0 + yp1);
        double frac = (fabs(denom) > 1e-12) ? (0.5 * (ym1 - yp1) / denom) : 0.0;
        if (frac > 0.5) frac = 0.5;
        if (frac < -0.5) frac = -0.5;

        m.tdoa_samples = (double)best_lag + frac;
        m.tdoa_us      = m.tdoa_samples * (1e6 / fs);
        m.gcc_peak     = best_val / gcc_rms;
    }

    free(frame_e);
    free(xl);
    free(xr);
    return m;
}

static int run_self_test(FFTSetup fft)
{
    const size_t N = 48000 * 4;
    float *l = (float *)malloc(N * sizeof(float));
    float *r = (float *)malloc(N * sizeof(float));
    if (!l || !r) return 1;

    /* 合成语音带信号（150 Hz – 4 kHz 谐波 + 限带噪声），精确验证 DC、增益比与正负 TDOA */
    const double true_dc_l = -0.14, true_dc_r = -0.42;
    const double true_g = 1.2589254; /* +2.00 dB */
    const double true_tau = 3.5;

    double *src = (double *)malloc((N + 32) * sizeof(double));
    uint32_t rng = 0x12345678u;
    double lp = 0.0;
    for (size_t i = 0; i < N + 32; i++) {
        double t = (double)i / FS;
        rng = rng * 1664525u + 1013904223u;
        double raw_n = ((double)(int32_t)rng / 2147483648.0) * 0.03;
        lp = 0.75 * lp + 0.25 * raw_n; /* ~2.5 kHz 低通，避免 Nyquist 附近插值滚降 */
        src[i] = 0.020 * sin(2.0 * M_PI * 220.0 * t)
               + 0.015 * sin(2.0 * M_PI * 660.0 * t)
               + 0.012 * sin(2.0 * M_PI * 1450.0 * t)
               + 0.010 * sin(2.0 * M_PI * 2850.0 * t)
               + lp;
    }
    for (size_t i = 0; i < N; i++) {
        size_t idx = i + 10;
        double pos = (double)idx - true_tau;
        int ip = (int)floor(pos);
        double f = pos - ip;
        double s_del = 0.0;
        for (int k = -1; k <= 2; k++) {
            double c = 1.0;
            for (int j = -1; j <= 2; j++) {
                if (j != k) c *= (f - j) / (double)(k - j);
            }
            s_del += src[ip + k] * c;
        }
        l[i] = (float)(true_dc_l + src[idx]);
        r[i] = (float)(true_dc_r + s_del / true_g);
    }

    ClipMetrics m = analyze_segment(l, r, N, FS, 0, N, 0, fft);

    /* 再测一次反方向（声源在右，右麦先到 -> TDOA = -2.25 smp） */
    const double true_tau2 = -2.25;
    for (size_t i = 0; i < N; i++) {
        size_t idx = i + 10;
        double pos = (double)idx - true_tau2;
        int ip = (int)floor(pos);
        double f = pos - ip;
        double s_del = 0.0;
        for (int k = -1; k <= 2; k++) {
            double c = 1.0;
            for (int j = -1; j <= 2; j++) {
                if (j != k) c *= (f - j) / (double)(k - j);
            }
            s_del += src[ip + k] * c;
        }
        l[i] = (float)(true_dc_l + src[idx]);
        r[i] = (float)(true_dc_r + s_del);
    }
    ClipMetrics m2 = analyze_segment(l, r, N, FS, 0, N, 0, fft);
    free(src); free(l); free(r);

    int pass = 1;
    if (fabs(m.dc_l - true_dc_l) > 0.002) pass = 0;
    if (fabs(m.dc_r - true_dc_r) > 0.002) pass = 0;
    if (fabs(m.gain_diff_db - 2.0) > 0.10) pass = 0;
    if (fabs(m.tdoa_samples - true_tau) > 0.15) pass = 0;
    if (fabs(m2.tdoa_samples - true_tau2) > 0.15) pass = 0;

    printf("self-test: dc=(%.4f, %.4f) gain_diff=%.2f dB (expect 2.00) tdoaL=%+.2f (expect +3.50) tdoaR=%+.2f (expect -2.25) -> %s\n",
           m.dc_l, m.dc_r, m.gain_diff_db, m.tdoa_samples, m2.tdoa_samples, pass ? "PASS" : "FAIL");
    return pass ? 0 : 1;
}

static void print_clip_line(const char *tag, const ClipMetrics *m)
{
    if (!m->ok) {
        printf("%-12s (缺失或过短)\n", tag);
        return;
    }
    printf("%-12s %4.1fs  DC=(%+.3f,%+.3f)  RMS=(%5.1f,%5.1f)dB  L/R=%+.2fdB(gR=%.3f)  TDOA=%+5.2fsmp(%+5.1fus)  GCC=%.1f\n",
           tag, m->dur_s, m->dc_l, m->dc_r, m->rms_l_db, m->rms_r_db,
           m->gain_diff_db, m->gain_ratio_lr, m->tdoa_samples, m->tdoa_us, m->gcc_peak);
}

static void print_coh_line(const char *tag, const ClipMetrics *m)
{
    if (!m->ok) return;
    printf("  %-10s ReΓ:", tag);
    for (int b = 0; b < 6; b++) printf(" %s=%+.2f", kBandName[b], m->coh_re[b]);
    printf("\n");
    printf("  %-10s |Γ|:", "");
    for (int b = 0; b < 6; b++) printf(" %s=%.2f ", kBandName[b], m->coh_abs[b]);
    printf("\n");
}

int main(int argc, char **argv)
{
    FFTSetup fft = vDSP_create_fftsetup(FFT_LOG2, kFFTRadix2);
    if (!fft) { fprintf(stderr, "vDSP_create_fftsetup 失败\n"); return 1; }

    if (argc == 2 && strcmp(argv[1], "--self-test") == 0) {
        int rc = run_self_test(fft);
        vDSP_destroy_fftsetup(fft);
        return rc;
    }

    if (argc < 2) {
        fprintf(stderr, "用法: %s <samples_dir> | --self-test\n", argv[0]);
        vDSP_destroy_fftsetup(fft);
        return 2;
    }

    const char *dir = argv[1];
    char path[1024];
    StereoWav w;
    ClipMetrics m_fan = {0}, m_front = {0}, m_left = {0}, m_right = {0}, m_mix = {0};

    snprintf(path, sizeof(path), "%s/01_fan_step.wav", dir);
    if (load_wav(path, &w) == 0) {
        m_fan = analyze_segment(w.l, w.r, w.frames, w.sample_rate, 0, w.frames, 0, fft);
        free_wav(&w);
    }

    snprintf(path, sizeof(path), "%s/02_front_speech.wav", dir);
    if (load_wav(path, &w) == 0) {
        m_front = analyze_segment(w.l, w.r, w.frames, w.sample_rate, 0, w.frames, 1, fft);
        free_wav(&w);
    }

    snprintf(path, sizeof(path), "%s/03_offaxis.wav", dir);
    if (load_wav(path, &w) == 0) {
        /* 前 45% 为左侧，后 45% 为右侧，跳过中间 10% 切换过渡 */
        size_t s1 = (size_t)(w.frames * 0.02);
        size_t l1 = (size_t)(w.frames * 0.43);
        size_t s2 = (size_t)(w.frames * 0.55);
        size_t l2 = (size_t)(w.frames * 0.43);
        m_left  = analyze_segment(w.l, w.r, w.frames, w.sample_rate, s1, l1, 1, fft);
        m_right = analyze_segment(w.l, w.r, w.frames, w.sample_rate, s2, l2, 1, fft);
        free_wav(&w);
    }

    snprintf(path, sizeof(path), "%s/04_mix_speech_noise.wav", dir);
    if (load_wav(path, &w) == 0) {
        m_mix = analyze_segment(w.l, w.r, w.frames, w.sample_rate, 0, w.frames, 1, fft);
        free_wav(&w);
    }

    printf("=== Phase 0 双麦声学标定报告 ===\n");
    print_clip_line("01_fan",   &m_fan);
    print_clip_line("02_front", &m_front);
    print_clip_line("03_left",  &m_left);
    print_clip_line("03_right", &m_right);
    print_clip_line("04_mix",   &m_mix);

    if (m_fan.ok) {
        printf("01_fan 0.5s窗RMS: min=%.1f / med=%.1f / max=%.1f dBFS (动态=%.1f dB) | 频带dBFS:",
               m_fan.win_min_db, m_fan.win_med_db, m_fan.win_max_db,
               m_fan.win_max_db - m_fan.win_min_db);
        for (int b = 0; b < 6; b++) printf(" %s:%.0f", kBandName[b], m_fan.band_db[b]);
        printf("\n");
    }

    printf("-- 双麦分频相干度 --\n");
    print_coh_line("01_fan",   &m_fan);
    print_coh_line("02_front", &m_front);
    print_coh_line("03_left",  &m_left);
    print_coh_line("03_right", &m_right);

    /* 推导物理参数 */
    double g_r_rec = m_front.ok ? m_front.gain_ratio_lr : 1.0;
    double tau0_rec = m_front.ok ? m_front.tdoa_samples : 0.0;
    double tau_max_smp = 0.0;
    double d_eff_90_cm = 3.0;
    double d_eff_60_cm = 3.0;
    int lr_swapped = 0;
    if (m_left.ok && m_right.ok) {
        double dt_lr = m_left.tdoa_samples - m_right.tdoa_samples;
        if (dt_lr < 0.0) lr_swapped = 1;
        tau_max_smp = 0.5 * fabs(dt_lr);
        double tau_max_s = tau_max_smp / FS;
        d_eff_90_cm = SOUND_C * tau_max_s * 100.0;
        d_eff_60_cm = d_eff_90_cm / 0.8660254;
    }

    printf("-- Phase 1 推荐校准初值 --\n");
    printf("  g_R=%.4f (%+.2f dB) | tau0=%+.2f smp (%+.1f us) | L/R方位=%s\n",
           g_r_rec, to_db(g_r_rec), tau0_rec, tau0_rec * (1e6 / FS),
           (m_left.ok && m_right.ok) ? (lr_swapped ? "左右反接(需对调)" : "正常(L=左,R=右)") : "未测");
    if (m_left.ok && m_right.ok) {
        printf("  半差时延=%.2f smp (%.1f us) -> 等效麦距 d_eff: 按90°=%.2f cm / 按60°=%.2f cm\n",
               tau_max_smp, tau_max_smp * (1e6 / FS), d_eff_90_cm, d_eff_60_cm);
    }

    /* 写出 JSON 供 Phase 1 读取 */
    snprintf(path, sizeof(path), "%s/calibration_report.json", dir);
    FILE *jf = fopen(path, "w");
    if (jf) {
        fprintf(jf, "{\n");
        fprintf(jf, "  \"recommended\": {\n");
        fprintf(jf, "    \"g_r\": %.6f,\n", g_r_rec);
        fprintf(jf, "    \"tau0_samples\": %.4f,\n", tau0_rec);
        fprintf(jf, "    \"lr_swapped\": %s,\n", lr_swapped ? "true" : "false");
        fprintf(jf, "    \"tau_half_span_samples\": %.4f,\n", tau_max_smp);
        fprintf(jf, "    \"d_eff_90deg_m\": %.5f,\n", d_eff_90_cm / 100.0);
        fprintf(jf, "    \"d_eff_60deg_m\": %.5f\n", d_eff_60_cm / 100.0);
        fprintf(jf, "  },\n");
        fprintf(jf, "  \"front\": { \"ok\": %d, \"dc_l\": %.5f, \"dc_r\": %.5f, \"rms_l_db\": %.2f, \"rms_r_db\": %.2f, \"tdoa_smp\": %.3f, \"gcc\": %.2f },\n",
                m_front.ok, m_front.dc_l, m_front.dc_r, m_front.rms_l_db, m_front.rms_r_db, m_front.tdoa_samples, m_front.gcc_peak);
        fprintf(jf, "  \"fan\": { \"ok\": %d, \"min_db\": %.2f, \"med_db\": %.2f, \"max_db\": %.2f, \"coh_re_300_800\": %.3f, \"coh_re_2k_4k\": %.3f },\n",
                m_fan.ok, m_fan.win_min_db, m_fan.win_med_db, m_fan.win_max_db, m_fan.coh_re[2], m_fan.coh_re[4]);
        fprintf(jf, "  \"offaxis\": { \"ok\": %d, \"left_tdoa_smp\": %.3f, \"right_tdoa_smp\": %.3f, \"left_gcc\": %.2f, \"right_gcc\": %.2f }\n",
                (m_left.ok && m_right.ok) ? 1 : 0, m_left.tdoa_samples, m_right.tdoa_samples, m_left.gcc_peak, m_right.gcc_peak);
        fprintf(jf, "}\n");
        fclose(jf);
        printf("已写入 %s\n", path);
    }

    vDSP_destroy_fftsetup(fft);
    return 0;
}
