/* Optional 48 kHz stereo speaker model. No embedded device responses. */
#ifndef NH_SPEAKER_H
#define NH_SPEAKER_H
#include "dsp.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    nh_fft_t fft;
    float reference_db;
    nh_conv_t fir[6];
    float window[1024], alpha;
    struct {
        int fill;
        float in[2][1024], re[4][1024], im[4][1024], power[2][513], balance[513];
        float tail[4][512], output[4][512], block[6][256];
    } st;
} nh_speaker_t;

static void nh_speaker_free(nh_speaker_t *s)
{
    if (!s) return;
    for (int i = 0; i < 6; ++i) nh_conv_free(&s->fir[i]);
    nh_fft_free(&s->fft);
    free(s);
}

/* NHSPK01 stores six little-endian float32 impulse responses. Read only
 * during instantiation. Invalid or mismatched calibrations leave the
 * ordinary speaker chain intact. */
static nh_speaker_t *nh_speaker_load(const char *path, const char *id, unsigned long fs)
{
    const uint32_t one = 1;
    if (!path || !*path || !id || !*id || fs != 48000 ||
        sizeof(float) != 4 || *(const unsigned char *)&one != 1) return NULL;
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    char magic[8], device[32];
    nh_speaker_t *s = NULL;
    float *taps = NULL;
    if (fread(magic, 1, 8, f) != 8 || memcmp(magic, "NHSPK01", 8) ||
        fread(device, 1, 32, f) != 32 || device[31] || strcmp(device, id)) goto fail;
    s = calloc(1, sizeof(*s));
    if (!s || fread(&s->reference_db, 4, 1, f) != 1 ||
        !(s->reference_db >= -60 && s->reference_db <= 0) ||
        nh_fft_init(&s->fft, 1024)) goto fail;
    for (int i = 0; i < 6; i++) {
        uint32_t n;
        if (fread(&n, 4, 1, f) != 1 || !n || n > 32768) goto fail;
        taps = malloc(n * sizeof(*taps));
        if (!taps || fread(taps, 4, n, f) != n) goto fail;
        for (uint32_t j = 0; j < n; j++)
            if (!(fabsf(taps[j]) <= 2.f)) goto fail;
        if (nh_conv_init(&s->fir[i], taps, (int)n, 256)) goto fail;
        free(taps);
        taps = NULL;
    }
    if (fgetc(f) != EOF || ferror(f)) goto fail;
    fclose(f);
    for (int i = 0; i < 1024; ++i)
        s->window[i] = (float)sin(i * (3.141592653589793 / 1024));
    s->alpha = 1.f - expf(-.64f);
    return s;
fail:
    free(taps);
    fclose(f);
    nh_speaker_free(s);
    return NULL;
}

static inline void nh_speaker_reset(nh_speaker_t *s)
{
    memset(&s->st, 0, sizeof s->st);
    s->st.fill = 256; /* emit the first half once both input hops arrive */
    for (int i = 0; i < 6; ++i) nh_conv_reset(&s->fir[i]);
}
static inline void nh_speaker_frame(nh_speaker_t *s)
{
    float (*re)[1024] = s->st.re, (*im)[1024] = s->st.im;
    for (int c = 0; c < 2; ++c) {
        for (int i = 0; i < 1024; ++i)
            re[c][i] = s->st.in[c][i] * s->window[i];
        nh_fft_run(&s->fft, re[c], NULL, re[c], im[c], 0);
    }
    /* f estimates the fraction outside the coherent center. g measures
     * left-right level asymmetry, distinct from a pure phase difference. */
    for (int k = 0; k <= 512; ++k) {
        float mr = (re[0][k] + re[1][k])*.5f, mi = (im[0][k] + im[1][k])*.5f;
        float dr = re[0][k] - mr, di = im[0][k] - mi;
        float p[2] = {mr*mr + mi*mi, dr*dr + di*di};
        for (int c = 0; c < 2; ++c)
            p[c] = sqrtf(s->st.power[c][k] += s->alpha * (p[c] - s->st.power[c][k]));
        float f = fminf(1.f, p[1] / (p[0] + 1e-18f));
        /* Estimate pan after subtracting coherent center energy. Equal
         * levels with a phase offset have no left-right level asymmetry. */
        float lr = mr*f + dr, li = mi*f + di, rr = mr*f - dr, ri = mi*f - di;
        float a = sqrtf(lr*lr + li*li), b = sqrtf(rr*rr + ri*ri);
        float pan = fabsf(a-b) / (a+b+1e-18f);
        float g = s->st.balance[k] += s->alpha * (pan - s->st.balance[k]);
        float coeff[4] = {1.f, f, f*g, .5f*(1.f+g)};
        for (int c = 0; c < 4; ++c) {
            re[c][k] = (c == 3 ? dr : mr)*coeff[c];
            im[c][k] = (c == 3 ? di : mi)*coeff[c];
            if (k && k < 512) { re[c][1024-k] = re[c][k]; im[c][1024-k] = -im[c][k]; }
        }
    }
    for (int c = 0; c < 4; ++c) {
        nh_fft_run(&s->fft, re[c], im[c], re[c], NULL, 1);
        for (int i = 0; i < 512; ++i) {
            s->st.output[c][i] = re[c][i]*s->window[i] + s->st.tail[c][i];
            s->st.tail[c][i] = re[c][i+512]*s->window[i+512];
        }
    }
    for (int c = 0; c < 2; ++c)
        memcpy(s->st.in[c], s->st.in[c]+512, 512*sizeof(float));
}

static inline void nh_speaker_mix(nh_speaker_t *s, float *l, float *r, float room, int offset)
{
    float (*b)[256] = s->st.block;
    for (int c = 0; c < 6; ++c)
        nh_conv_run(&s->fir[c], s->st.output[c < 4 ? c : 0] + offset, b[c]);
    for (int i = 0; i < 256; ++i) {
        float mid = b[0][i]+b[1][i]+b[2][i];
        l[i] = mid+b[3][i]+room*b[4][i];
        r[i] = mid-b[3][i]+room*b[5][i];
    }
}

static inline void nh_speaker_run(nh_speaker_t *s, float *l, float *r, float room)
{
    int pos = s->st.fill;
    memcpy(s->st.in[0]+512+pos, l, 256*sizeof(float));
    memcpy(s->st.in[1]+512+pos, r, 256*sizeof(float));
    if (pos) nh_speaker_frame(s);
    s->st.fill = 256 - pos;
    nh_speaker_mix(s, l, r, room, s->st.fill);
}

#endif
