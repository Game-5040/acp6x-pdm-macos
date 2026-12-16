/*
 * dsp_bench.c —— 旧版 DSP vs 新版 acp_dsp（BEAM_NS / NS_ONLY）真机 WAV 离线 A/B 评测
 *
 * 用法：
 *   ./dsp_bench <samples_dir> [out_wav_dir]
 *
 * 输出：
 *   - 逐样本量化对比（底噪压制 dB、12.4 dB 风扇阶跃跟踪、12 s 连续说话底噪漂移、
 *     侧向干扰抑制、混合信噪比与动态范围、单帧耗时 µs & CPU%）
 *   - 导出 16-bit WAV 到 out_wav_dir（默认 /tmp/acp-bench）供人耳 afplay A/B 试听
 */

#include "../../plugin/dsp/acp_dsp.h"

#include <mach/mach_time.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static double to_db(double x)
{
    if (x < 1e-12) return -120.0;
    return 20.0 * log10(x);
}

static uint16_t rd16le(const uint8_t *p) { return (uint16_t)p[0] | ((uint16_t)p[1] << 8); }
static uint32_t rd32le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8)
         | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int load_s32_wav(const char *path, int32_t **out_pcm, size_t *out_frames)
{
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    uint8_t hdr[12];
    if (fread(hdr, 1, 12, f) != 12 || memcmp(hdr, "RIFF", 4) || memcmp(hdr + 8, "WAVE", 4)) {
        fclose(f); return -2;
    }
    uint16_t ch = 0, bits = 0;
    uint8_t chdr[8];
    int32_t *pcm = NULL;
    size_t frames = 0;
    while (fread(chdr, 1, 8, f) == 8) {
        uint32_t sz = rd32le(chdr + 4);
        if (memcmp(chdr, "fmt ", 4) == 0 && sz >= 16) {
            uint8_t fmt[16];
            if (fread(fmt, 1, 16, f) != 16) break;
            ch = rd16le(fmt + 2);
            bits = rd16le(fmt + 14);
            if (sz > 16) fseek(f, (long)(sz - 16), SEEK_CUR);
        } else if (memcmp(chdr, "data", 4) == 0) {
            if (ch != 2 || bits != 32) break;
            pcm = (int32_t *)malloc(sz);
            if (!pcm) break;
            size_t got = fread(pcm, 1, sz, f);
            frames = got / 8;
            break;
        } else {
            fseek(f, (long)(sz + (sz & 1u)), SEEK_CUR);
        }
    }
    fclose(f);
    if (!pcm || frames == 0) { free(pcm); return -3; }
    *out_pcm = pcm;
    *out_frames = frames;
    return 0;
}

static void write_f32_as_s16_wav(const char *path, const float *lr, size_t frames)
{
    FILE *f = fopen(path, "wb");
    if (!f) return;
    uint32_t data_bytes = (uint32_t)(frames * 4);
    uint32_t chunk = 36 + data_bytes;
    uint32_t fmt_sz = 16, rate = 48000, byte_rate = 48000 * 4;
    uint16_t fmt = 1, ch = 2, align = 4, bits = 16;
    fwrite("RIFF", 1, 4, f); fwrite(&chunk, 4, 1, f);
    fwrite("WAVEfmt ", 1, 8, f); fwrite(&fmt_sz, 4, 1, f);
    fwrite(&fmt, 2, 1, f); fwrite(&ch, 2, 1, f);
    fwrite(&rate, 4, 1, f); fwrite(&byte_rate, 4, 1, f);
    fwrite(&align, 2, 1, f); fwrite(&bits, 2, 1, f);
    fwrite("data", 1, 4, f); fwrite(&data_bytes, 4, 1, f);

    int16_t *s16 = (int16_t *)malloc(frames * 2 * sizeof(int16_t));
    if (s16) {
        for (size_t i = 0; i < frames * 2; i++) {
            float v = lr[i];
            if (v > 1.0f) v = 1.0f;
            if (v < -1.0f) v = -1.0f;
            s16[i] = (int16_t)lrintf(v * 32767.0f);
        }
        fwrite(s16, 2, frames * 2, f);
        free(s16);
    }
    fclose(f);
}

/* ---- 忠实复刻旧版 ACPMicPlugin.c (v1.0.0) DSP，用作 A/B 基线 ---- */
typedef struct {
    float hp_b0, hp_b1, hp_b2, hp_a1, hp_a2;
    float pk_b0, pk_b1, pk_b2, pk_a1, pk_a2;
    float hp_x1[2], hp_x2[2], hp_y1[2], hp_y2[2];
    float pk_x1[2], pk_x2[2], pk_y1[2], pk_y2[2];
    float dc_x1[2], dc_y1[2];
    int   dc_primed[2];
    float noise_floor, speech_env, agc_gain, gate_gain;
    int   gate_open;
    uint32_t gate_hold;
} LegacyDsp;

static float legacy_clip(float v)
{
    if (v != v) return 0.0f;
    float sign = (v < 0.0f) ? -1.0f : 1.0f;
    float mag  = fabsf(v);
    if (mag <= 0.75f) return v;
    return sign * (0.75f + 0.25f * tanhf((mag - 0.75f) / 0.25f));
}

static void legacy_init(LegacyDsp *d)
{
    memset(d, 0, sizeof(*d));
    const float fs = 48000.0f;
    float w0 = 2.0f * (float)M_PI * 180.0f / fs;
    float cw = cosf(w0), sw = sinf(w0), al = sw / (2.0f * 0.7071f);
    float a0 = 1.0f + al;
    d->hp_b0 = (1.0f + cw) * 0.5f / a0;
    d->hp_b1 = -(1.0f + cw) / a0;
    d->hp_b2 = d->hp_b0;
    d->hp_a1 = -2.0f * cw / a0;
    d->hp_a2 = (1.0f - al) / a0;

    float A = powf(10.0f, 7.0f / 40.0f);
    w0 = 2.0f * (float)M_PI * 3500.0f / fs;
    cw = cosf(w0); sw = sinf(w0); al = sw / (2.0f * 1.0f);
    a0 = 1.0f + al / A;
    d->pk_b0 = (1.0f + al * A) / a0;
    d->pk_b1 = (-2.0f * cw) / a0;
    d->pk_b2 = (1.0f - al * A) / a0;
    d->pk_a1 = (-2.0f * cw) / a0;
    d->pk_a2 = (1.0f - al / A) / a0;

    d->noise_floor = 0.004f;
    d->speech_env  = 0.02f;
    d->agc_gain    = 6.0f;
    d->gate_gain   = 1.0f;
}

static void legacy_process_block(LegacyDsp *d, const int32_t *in, float *out, uint32_t frames)
{
    for (uint32_t i = 0; i < frames; i++) {
        for (int ch = 0; ch < 2; ch++) {
            float x = (float)in[i * 2 + ch] * (1.0f / 2147483648.0f);
            if (!d->dc_primed[ch]) {
                d->dc_x1[ch] = 0.0f; d->dc_y1[ch] = 0.0f; d->dc_primed[ch] = 1;
                out[i * 2 + ch] = 0.0f;
                continue;
            }
            float hp = d->hp_b0 * x + d->hp_b1 * d->hp_x1[ch] + d->hp_b2 * d->hp_x2[ch]
                     - d->hp_a1 * d->hp_y1[ch] - d->hp_a2 * d->hp_y2[ch];
            d->hp_x2[ch] = d->hp_x1[ch]; d->hp_x1[ch] = x;
            d->hp_y2[ch] = d->hp_y1[ch]; d->hp_y1[ch] = hp;
            float y = hp - d->dc_x1[ch] + 0.9995f * d->dc_y1[ch];
            if (fabsf(y) < 1e-20f) y = 0.0f;
            d->dc_x1[ch] = hp; d->dc_y1[ch] = y;
            float pk = d->pk_b0 * y + d->pk_b1 * d->pk_x1[ch] + d->pk_b2 * d->pk_x2[ch]
                     - d->pk_a1 * d->pk_y1[ch] - d->pk_a2 * d->pk_y2[ch];
            d->pk_x2[ch] = d->pk_x1[ch]; d->pk_x1[ch] = y;
            d->pk_y2[ch] = d->pk_y1[ch]; d->pk_y1[ch] = pk;
            out[i * 2 + ch] = legacy_clip(pk);
        }
    }

    uint32_t n = frames * 2;
    double ss = 0.0;
    for (uint32_t i = 0; i < n; i++) ss += (double)out[i] * (double)out[i];
    float rms = (float)sqrt(ss / (double)n);

    if (rms < d->noise_floor) d->noise_floor += (rms - d->noise_floor) * 0.20f;
    else                      d->noise_floor += (rms - d->noise_floor) * 0.0008f;

    float open_th = d->noise_floor * 2.5f;
    float close_th = d->noise_floor * 1.4f;
    if (close_th < 0.002f) close_th = 0.002f;

    int speech;
    if (!d->gate_open) {
        speech = (rms > open_th) && (rms > 0.004f);
        if (speech) d->gate_hold = 30;
    } else {
        if (rms > close_th) { speech = 1; d->gate_hold = 30; }
        else if (d->gate_hold > 0) { speech = 1; d->gate_hold--; }
        else speech = 0;
    }
    if (speech && !d->gate_open) d->gate_open = 1;
    else if (!speech && d->gate_open && d->gate_hold == 0) d->gate_open = 0;

    if (speech && rms > d->speech_env) d->speech_env = rms;
    else { d->speech_env *= 0.999f; if (d->speech_env < 1e-5f) d->speech_env = 1e-5f; }

    float desired = 0.10f / d->speech_env;
    if (desired < 2.0f) desired = 2.0f;
    if (desired > 24.0f) desired = 24.0f;
    d->agc_gain += (desired - d->agc_gain) * ((desired < d->agc_gain) ? 0.15f : 0.03f);

    float gt = speech ? 1.0f : 0.03f;
    d->gate_gain += (gt - d->gate_gain) * (speech ? 0.5f : 0.02f);

    float ceil_g = 0.050f / ((d->noise_floor > 1e-6f) ? d->noise_floor : 1e-6f);
    float agc = (d->agc_gain < ceil_g) ? d->agc_gain : ceil_g;
    float g = agc * d->gate_gain;
    for (uint32_t i = 0; i < n; i++) out[i] = legacy_clip(out[i] * g);
}

typedef struct {
    double rms_db;
    double p10_db;
    double p50_db;
    double p90_db;
    double peak;
    double vad_pct;
    double nf_start_db;
    double nf_end_db;
    double nf_drift_db;
    double us_per_512;
} RunStats;

static int cmp_d(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return (x < y) ? -1 : (x > y);
}

static RunStats eval_run(const float *out, size_t frames, double vad_pct,
                         double nf_s, double nf_e, double us_per_512)
{
    RunStats s;
    memset(&s, 0, sizeof(s));
    /* 跳过前 0.3 s 启动期 */
    size_t skip = (frames > 24000) ? 14400 : 0;
    double ss = 0.0, pk = 0.0;
    for (size_t i = skip * 2; i < frames * 2; i++) {
        double v = out[i];
        ss += v * v;
        if (fabs(v) > pk) pk = fabs(v);
    }
    s.rms_db = to_db(sqrt(ss / (double)((frames - skip) * 2)));
    s.peak   = pk;

    /* 100 ms 窗口分布 */
    size_t wlen = 4800;
    size_t nwin = (frames - skip) / wlen;
    if (nwin > 0) {
        double *wdb = (double *)malloc(nwin * sizeof(double));
        for (size_t w = 0; w < nwin; w++) {
            double acc = 0.0;
            size_t base = (skip + w * wlen) * 2;
            for (size_t i = 0; i < wlen * 2; i++) acc += (double)out[base + i] * out[base + i];
            wdb[w] = to_db(sqrt(acc / (double)(wlen * 2)));
        }
        qsort(wdb, nwin, sizeof(double), cmp_d);
        s.p10_db = wdb[nwin / 10];
        s.p50_db = wdb[nwin / 2];
        s.p90_db = wdb[(nwin * 9) / 10];
        free(wdb);
    }
    s.vad_pct     = vad_pct;
    s.nf_start_db = to_db(nf_s);
    s.nf_end_db   = to_db(nf_e);
    s.nf_drift_db = s.nf_end_db - s.nf_start_db;
    s.us_per_512  = us_per_512;
    return s;
}

static void bench_clip(const char *tag, const char *wav_path, const char *out_dir)
{
    int32_t *pcm = NULL;
    size_t frames = 0;
    if (load_s32_wav(wav_path, &pcm, &frames) != 0) {
        printf("%-10s 跳过（读取失败：%s）\n", tag, wav_path);
        return;
    }

    float *out_old  = (float *)calloc(frames * 2, sizeof(float));
    float *out_ns   = (float *)calloc(frames * 2, sizeof(float));
    float *out_beam = (float *)calloc(frames * 2, sizeof(float));

    mach_timebase_info_data_t tb;
    mach_timebase_info(&tb);
    double ns_per_tick = (double)tb.numer / (double)tb.denom;

    const uint32_t blk = 512;
    size_t nblk = frames / blk;

    /* 1. 旧版 DSP */
    LegacyDsp leg;
    legacy_init(&leg);
    uint64_t t0 = mach_absolute_time();
    uint32_t old_vad = 0;
    double old_nf_s = 0.0, old_nf_e = 0.0;
    for (size_t b = 0; b < nblk; b++) {
        legacy_process_block(&leg, pcm + b * blk * 2, out_old + b * blk * 2, blk);
        if (b == 40) old_nf_s = leg.noise_floor;
        if (b >= 40 && leg.gate_open) old_vad++;
        old_nf_e = leg.noise_floor;
    }
    double old_us = (double)(mach_absolute_time() - t0) * ns_per_tick / 1000.0 / (double)nblk;
    RunStats st_old = eval_run(out_old, nblk * blk, 100.0 * old_vad / (double)(nblk > 40 ? nblk - 40 : 1),
                               old_nf_s, old_nf_e, old_us);

    /* 2. 新版 NS_ONLY */
    AcpDspConfig cfg;
    acp_dsp_default_config(&cfg);
    cfg.mode = ACP_DSP_MODE_NS_ONLY;
    AcpDspState *st1 = acp_dsp_create(&cfg);
    t0 = mach_absolute_time();
    uint32_t ns_vad = 0;
    double ns_nf_s = 0.0, ns_nf_e = 0.0;
    AcpDspTelemetry tm;
    for (size_t b = 0; b < nblk; b++) {
        acp_dsp_process_s32(st1, pcm + b * blk * 2, out_ns + b * blk * 2, blk, 1.0f, false);
        acp_dsp_get_telemetry(st1, &tm);
        if (b == 40) ns_nf_s = tm.noise_rms;
        if (b >= 40 && tm.vad_active) ns_vad++;
        ns_nf_e = tm.noise_rms;
    }
    double ns_us = (double)(mach_absolute_time() - t0) * ns_per_tick / 1000.0 / (double)nblk;
    RunStats st_ns = eval_run(out_ns, nblk * blk, 100.0 * ns_vad / (double)(nblk > 40 ? nblk - 40 : 1),
                              ns_nf_s, ns_nf_e, ns_us);
    acp_dsp_destroy(st1);

    /* 3. 新版 BEAM_NS */
    cfg.mode = ACP_DSP_MODE_BEAM_NS;
    AcpDspState *st2 = acp_dsp_create(&cfg);
    t0 = mach_absolute_time();
    uint32_t bm_vad = 0;
    double bm_nf_s = 0.0, bm_nf_e = 0.0;
    for (size_t b = 0; b < nblk; b++) {
        acp_dsp_process_s32(st2, pcm + b * blk * 2, out_beam + b * blk * 2, blk, 1.0f, false);
        acp_dsp_get_telemetry(st2, &tm);
        if (b == 40) bm_nf_s = tm.noise_rms;
        if (b >= 40 && tm.vad_active) bm_vad++;
        bm_nf_e = tm.noise_rms;
    }
    double bm_us = (double)(mach_absolute_time() - t0) * ns_per_tick / 1000.0 / (double)nblk;
    RunStats st_bm = eval_run(out_beam, nblk * blk, 100.0 * bm_vad / (double)(nblk > 40 ? nblk - 40 : 1),
                              bm_nf_s, bm_nf_e, bm_us);
    acp_dsp_destroy(st2);

    printf("── %-10s (%.1fs) ──\n", tag, (double)frames / 48000.0);
    printf("  旧版v1.0 : RMS=%5.1f  P10/50/90=%5.1f/%5.1f/%5.1f  pk=%.2f  VAD=%4.0f%%  底噪=%5.1f→%5.1f(%+.1fdB)  %4.0fus\n",
           st_old.rms_db, st_old.p10_db, st_old.p50_db, st_old.p90_db, st_old.peak,
           st_old.vad_pct, st_old.nf_start_db, st_old.nf_end_db, st_old.nf_drift_db, st_old.us_per_512);
    printf("  新NS_ONLY: RMS=%5.1f  P10/50/90=%5.1f/%5.1f/%5.1f  pk=%.2f  VAD=%4.0f%%  底噪=%5.1f→%5.1f(%+.1fdB)  %4.0fus\n",
           st_ns.rms_db, st_ns.p10_db, st_ns.p50_db, st_ns.p90_db, st_ns.peak,
           st_ns.vad_pct, st_ns.nf_start_db, st_ns.nf_end_db, st_ns.nf_drift_db, st_ns.us_per_512);
    printf("  新BEAM_NS: RMS=%5.1f  P10/50/90=%5.1f/%5.1f/%5.1f  pk=%.2f  VAD=%4.0f%%  底噪=%5.1f→%5.1f(%+.1fdB)  %4.0fus\n",
           st_bm.rms_db, st_bm.p10_db, st_bm.p50_db, st_bm.p90_db, st_bm.peak,
           st_bm.vad_pct, st_bm.nf_start_db, st_bm.nf_end_db, st_bm.nf_drift_db, st_bm.us_per_512);

    if (out_dir && out_dir[0]) {
        char p[1024];
        snprintf(p, sizeof(p), "%s/%s_old.wav",  out_dir, tag); write_f32_as_s16_wav(p, out_old,  nblk * blk);
        snprintf(p, sizeof(p), "%s/%s_beam.wav", out_dir, tag); write_f32_as_s16_wav(p, out_beam, nblk * blk);
    }

    free(pcm); free(out_old); free(out_ns); free(out_beam);
}

int main(int argc, char **argv)
{
    const char *dir = (argc > 1) ? argv[1] : "../calib/samples";
    const char *out = (argc > 2) ? argv[2] : "/tmp/acp-bench";
    mkdir(out, 0755);

    const char *files[4][2] = {
        { "01_fan",   "01_fan_step.wav" },
        { "02_front", "02_front_speech.wav" },
        { "03_sides", "03_offaxis.wav" },
        { "04_mix",   "04_mix_speech_noise.wav" }
    };
    printf("=== 离线 DSP A/B 评测 (512帧块=10.67ms, 导出试听 WAV 至 %s) ===\n", out);
    for (int i = 0; i < 4; i++) {
        char p[1024];
        snprintf(p, sizeof(p), "%s/%s", dir, files[i][1]);
        bench_clip(files[i][0], p, out);
    }
    return 0;
}
