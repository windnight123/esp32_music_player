/* resampler.c - 整数倍流式重采样（抽取/插值），只给 R1 的极端采样率兜底 */
#include <math.h>
#include <string.h>

#include "audio_proc.h"

#define PI 3.14159265358979323846

static inline int16_t sat16(int64_t v)
{
    if (v > 32767) return 32767;
    if (v < -32768) return -32768;
    return (int16_t)v;
}

/* Q15 量化饱和：归一化系数可能正好是 1.0（32768），
 * 直接转 int16_t 会回绕成 -32768，导致该相位系数和变成 -1。 */
static inline int16_t coef_q15(double v)
{
    long q = lrint(v);
    if (q > 32767) q = 32767;
    if (q < -32768) q = -32768;
    return (int16_t)q;
}

/* fc 是相对采样率的归一化截止频率（cycles/sample）。
 * interp>0 时按多相方式逐相位归一化。 */
static void build_coef(int16_t *coef, int taps, double fc, int interp)
{
    double h[RESAMPLER_MAX_TAPS];
    double sum = 0.0;
    int    center = (taps - 1) / 2;

    for (int k = 0; k < taps; k++) {
        double x = (double)(k - center);
        double s = (fabs(x) < 1e-9) ? (2.0 * fc)
                                     : (sin(2.0 * PI * fc * x) / (PI * x));
        double n = (double)k / (double)(taps - 1);
        double w = 0.42 - 0.5 * cos(2.0 * PI * n) + 0.08 * cos(4.0 * PI * n);
        h[k] = s * w;
        sum += h[k];
    }

    if (interp > 0) {
        int L = interp;
        for (int p = 0; p < L; p++) {
            double ps = 0.0;
            for (int j = 0; p + j * L < taps; j++) {
                ps += h[p + j * L];
            }
            if (fabs(ps) < 1e-9) {
                ps = 1.0;
            }
            for (int j = 0; p + j * L < taps; j++) {
                int idx = p + j * L;
                coef[idx] = coef_q15(h[idx] / ps * 32768.0);
            }
        }
    } else {
        if (fabs(sum) < 1e-9) {
            sum = 1.0;
        }
        for (int k = 0; k < taps; k++) {
            coef[k] = coef_q15(h[k] / sum * 32768.0);
        }
    }
}

esp_err_t resampler_init(resampler_t *rs, uint32_t in_rate, uint32_t out_rate)
{
    if (rs == NULL || in_rate == 0 || out_rate == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(rs, 0, sizeof(*rs));
    rs->in_rate  = in_rate;
    rs->out_rate = out_rate;
    rs->taps     = RESAMPLER_MAX_TAPS;

    if (in_rate == out_rate) {
        rs->mode = 0;
        return ESP_OK;
    }
    if (in_rate % out_rate == 0) {
        uint32_t d = in_rate / out_rate;
        if (d < 2 || d > 16) {
            return ESP_ERR_NOT_SUPPORTED;
        }
        rs->mode   = 1;
        rs->factor = (uint8_t)d;
        build_coef(rs->coef, rs->taps, 0.5 / (double)d, 0);
        return ESP_OK;
    }
    if (out_rate % in_rate == 0) {
        uint32_t l = out_rate / in_rate;
        if (l < 2 || l > 32) {
            return ESP_ERR_NOT_SUPPORTED;
        }
        rs->mode   = 2;
        rs->factor = (uint8_t)l;
        build_coef(rs->coef, rs->taps, 0.5 / (double)l, (int)l);
        return ESP_OK;
    }
    return ESP_ERR_NOT_SUPPORTED;
}

void resampler_reset(resampler_t *rs)
{
    if (rs == NULL) {
        return;
    }
    memset(rs->hist, 0, sizeof(rs->hist));
    rs->head   = 0;
    rs->hist_n = 0;
}

size_t resampler_max_out(size_t in_frames, const resampler_t *rs)
{
    if (rs == NULL) {
        return in_frames;
    }
    if (rs->mode == 1) {
        return in_frames / rs->factor + 1;
    }
    if (rs->mode == 2) {
        return in_frames * rs->factor;
    }
    return in_frames;
}

size_t resampler_process(resampler_t *rs, const int16_t *in, size_t in_frames,
                         int16_t *out, size_t out_cap_frames)
{
    if (rs == NULL || in == NULL || out == NULL) {
        return 0;
    }
    if (rs->mode == 0) {
        size_t n = in_frames < out_cap_frames ? in_frames : out_cap_frames;
        memcpy(out, in, n * 2 * sizeof(int16_t));
        return n;
    }

    size_t on = 0;
    int    taps = rs->taps;

    if (rs->mode == 1) {
        int D = rs->factor;
        for (size_t i = 0; i < in_frames; i++) {
            rs->hist[rs->head][0] = in[i * 2];
            rs->hist[rs->head][1] = in[i * 2 + 1];
            rs->head = (uint8_t)((rs->head + 1) % RESAMPLER_HIST_FRAMES);
            rs->hist_n++;
            if (rs->hist_n < (uint32_t)taps ||
                ((rs->hist_n - (uint32_t)taps) % (uint32_t)D) != 0) {
                continue;
            }
            if (on >= out_cap_frames) {
                return on;
            }
            int64_t acc0 = 0, acc1 = 0;
            for (int k = 0; k < taps; k++) {
                int idx = (int)((rs->head + RESAMPLER_HIST_FRAMES - 1 - (uint8_t)k)
                                % RESAMPLER_HIST_FRAMES);
                acc0 += (int64_t)rs->hist[idx][0] * rs->coef[k];
                acc1 += (int64_t)rs->hist[idx][1] * rs->coef[k];
            }
            out[on * 2]     = sat16(acc0 >> 15);
            out[on * 2 + 1] = sat16(acc1 >> 15);
            on++;
        }
        return on;
    }

    /* 插值：每个输入帧输出 L 帧 */
    int L = rs->factor;
    int J = (taps + L - 1) / L;
    for (size_t i = 0; i < in_frames; i++) {
        rs->hist[rs->head][0] = in[i * 2];
        rs->hist[rs->head][1] = in[i * 2 + 1];
        rs->head = (uint8_t)((rs->head + 1) % RESAMPLER_HIST_FRAMES);
        rs->hist_n++;
        if (rs->hist_n < (uint32_t)J) {
            continue;
        }
        for (int p = 0; p < L; p++) {
            if (on >= out_cap_frames) {
                return on;
            }
            int64_t acc0 = 0, acc1 = 0;
            for (int j = 0; j < J; j++) {
                int ci = p + j * L;
                if (ci >= taps) {
                    break;
                }
                int idx = (int)((rs->head + RESAMPLER_HIST_FRAMES - 1 - (uint8_t)j)
                                % RESAMPLER_HIST_FRAMES);
                acc0 += (int64_t)rs->hist[idx][0] * rs->coef[ci];
                acc1 += (int64_t)rs->hist[idx][1] * rs->coef[ci];
            }
            out[on * 2]     = sat16(acc0 >> 15);
            out[on * 2 + 1] = sat16(acc1 >> 15);
            on++;
        }
    }
    return on;
}
