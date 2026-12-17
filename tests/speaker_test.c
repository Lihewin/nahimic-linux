/* Device-free speaker calibration and impulse test. */
#include "speaker.h"
#include <assert.h>

static void fixture(const char *path, float last)
{
    FILE *f = fopen(path, "wb");
    assert(f);
    char id[32] = "test";
    float db = -10;
    fwrite("NHSPK01", 1, 8, f);
    fwrite(id, 1, sizeof id, f);
    fwrite(&db, 4, 1, f);
    for (int i = 0; i < 6; i++) {
        uint32_t n = i < 4 ? 1 : 1025;
        float x[1025] = {0};
        if (!i) x[0] = 1;
        if (i >= 4) x[1024] = i == 4 ? .5f : last;
        fwrite(&n, 4, 1, f);
        fwrite(x, 4, n, f);
    }
    assert(!fclose(f));
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    const uint32_t one = 1;
    if (*(const unsigned char *)&one != 1) return 0;
    fixture(argv[1], NAN);
    assert(!nh_speaker_load(argv[1], "test", 48000));
    fixture(argv[1], -.5f);
    assert(!nh_speaker_load(argv[1], "other", 48000));
    assert(!nh_speaker_load(argv[1], "test", 44100));
    nh_speaker_t *s = nh_speaker_load(argv[1], "test", 48000);
    assert(s && s->reference_db == -10);
    for (int trial = 0; trial < 3; trial++) {
        float room = trial * .5f;
        nh_speaker_reset(s);
        for (int hop = 0; hop < 10; hop++) {
            float l[256] = {0}, r[256] = {0};
            if (!hop) l[0] = r[0] = 1.f;
            nh_speaker_run(s, l, r, room);
            for (int k = 0; k < 256; k++) {
                int t = hop * 256 + k;
                float direct = t == 768, tail = t == 1792 ? room * .5f : 0;
                assert(fabsf(l[k] - (direct + tail)) < 1e-5f);
                assert(fabsf(r[k] - (direct - tail)) < 1e-5f);
            }
        }
    }
    nh_speaker_free(s);
    FILE *f = fopen(argv[1], "a");
    assert(f);
    fputc(1, f);
    fclose(f);
    assert(!nh_speaker_load(argv[1], "test", 48000));
    puts("PASS: speaker calibration, reset, latency and room gain");
    return 0;
}
