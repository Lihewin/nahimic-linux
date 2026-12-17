/* nahimic-linux: LADSPA plugin implementing the Nahimic APO4 device chain.
 *
 * Signal order follows g_RenderGlobal_desc from NahimicAPO4.dll:
 *   input gain -> bass/treble/voice shelving -> 10 band EQ -> device
 *   optimisation FIR (partitioned convolution) -> DRC -> output gain ->
 *   volume dependent bass enhancement -> 3 band speaker protection ->
 *   limiter -> clipper
 *
 * Live state (mode, switches, gains, meters) is exchanged with the TUI through
 * a small POSIX shared memory block, see ctl.h. With no TUI running the plugin
 * falls back to $XDG_CONFIG_HOME/nahimic-linux/config.ini and its built-ins.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <time.h>
#include <unistd.h>

#include "ctl.h"
#include "device.h"
#include "dsp.h"
#include "ini.h"
#include "ladspa.h"
#include "profiles.h"
#include "speaker.h"

#define HOP 256
#define LOOKAHEAD 64
#define LIMIT_CEIL 0.891f  /* -1 dBFS */

static void *nh_instantiate(const LADSPA_Descriptor *d, unsigned long fs);
static void nh_connect_port(LADSPA_Handle h, unsigned long port, float *data);
static void nh_activate(LADSPA_Handle h);
static void nh_run(LADSPA_Handle h, unsigned long n);
static void nh_cleanup(LADSPA_Handle h);

/* Four audio ports only. A control port here is dangerous: the filter-chain
 * host does not honour LADSPA_HINT_DEFAULT_0 and sets an unset control to its
 * upper bound, which turned a "Bypass" port into a permanently active bypass
 * and made every setting inaudible while the meters kept moving. */
static const LADSPA_PortDescriptor nh_ports[] = {
    LADSPA_PORT_INPUT | LADSPA_PORT_AUDIO,
    LADSPA_PORT_INPUT | LADSPA_PORT_AUDIO,
    LADSPA_PORT_OUTPUT | LADSPA_PORT_AUDIO,
    LADSPA_PORT_OUTPUT | LADSPA_PORT_AUDIO,
};

static const char *nh_port_names[] = {
    "Input L", "Input R", "Output L", "Output R",
};

static const LADSPA_PortRangeHint nh_hints[] = {
    { 0, 0, 0 }, { 0, 0, 0 }, { 0, 0, 0 }, { 0, 0, 0 },
};

static const LADSPA_Descriptor nh_descriptor = {
    0x4E484D01, "nahimic_apo4_chain", LADSPA_PROPERTY_HARD_RT_CAPABLE,
    "Nahimic APO4 device chain (Linux port)", "nahimic-linux", "GPL-2.0-or-later",
    4, nh_ports, nh_port_names, nh_hints, NULL,
    nh_instantiate, nh_connect_port, nh_activate, nh_run, NULL, NULL, NULL, nh_cleanup,
};

typedef struct {
    float fs;
    int hop;
    const nh_profile_t *prof;
    char hwid[64];

    /* ports */
    const float *in[2];
    float *out[2];
    int bypass_flag;

    /* shared control */
    nh_ctl_t *ctl;
    int ctl_fd;
    dev_t ctl_dev;
    ino_t ctl_ino;
    int ctl_checked;

    /* config fallback */
    nh_ini_t ini;

    /* protection thresholds in dBFS per split band */
    float prot_thr[3];
    float attack_s, release_s;

    /* engines */
    nh_bq_t bass[2], treble[2], voice[2];
    nh_bq_t eq[NH_MAX_BANDS][2];
    nh_conv_t conv[2];
    nh_speaker_t *speaker;
    int speaker_active, speaker_follow_widen;
    float room[NAHIMIC_NUM_MODES];
    nh_hrir_t hrir;
    nh_spatial_t spatial;
    int spatial_ready;
    float a_spatial_angle;
    nh_bq_t peq[10][2];
    int peq_count;
    int a_peq_on[10], a_peq_type[10];
    float a_peq_freq[10], a_peq_gain[10], a_peq_q[10];
    nh_bq_t widen_hp[2], widen_lp[2];
    float a_widen_width;

    nh_drc_t drc;
    int drc_ready;
    nh_prot_t prot;
    int prot_ready;
    int a_prot_bands;
    nh_bq_t bass_dyn[2];
    nh_mbcomp_t comp;
    int comp_ready;
    float a_comp_thr, a_comp_rate;
    int a_comp_bands;
    float a_bass_dyn;

    /* current vs applied parameter set */
    float a_bass, a_treble, a_voice;
    float a_eq[NH_MAX_BANDS];
    int a_mode, a_preset;
    float a_in_gain, a_out_gain;

    /* dynamic state */
    nh_env_t drc_env;
    float drc_gr_db;
    nh_env_t prot_env[3];
    float prot_gr_db[3];
    nh_ramp_t in_ramp, out_ramp;
    float bass_dyn_gain_db;

    /* limiter */
    float la[2][LOOKAHEAD];
    int la_pos;
    float lim_gain;
    float lim_atk, lim_rel;

    /* block buffers */
    float inb[2][HOP], pre[2][HOP], outb[2][HOP];
    int fill;

    /* meters */
    float peak[2], rms[2];
    double cpu_acc;
    struct timespec cpu_win_start;
    int have_win;
    int hops_since_check;
} nh_inst_t;

/* --------------------------------------------------------------- helpers */

typedef struct {
    int mode, sw[NH_SW_COUNT], preset;
    float bass, treble, voice, in_gain, out_gain, volume;
    float eq_custom[NH_MAX_BANDS];
    int comp_bands;
    int spatial_on;
    float spatial_angle;
    int widen_on, vboost_on;
    int peq_n, peq_type[10], peq_on_slot[10];
    float peq_freq[10], peq_gain[10], peq_q[10];
    float widen_width, vboost_db;
    float comp_thr, comp_rate, comp_ref, comp_attack, comp_release;
    int have;
} nh_params_t;


static float mode_bass_db(int mode, const nh_ctl_t *c, int sw_on)
{
    if (!sw_on) return 0.f;
    const nahimic_mode_t *m = &nahimic_modes[mode % NAHIMIC_NUM_MODES];
    float base = m->bass_state > 0.5f ? m->bass_gain : 0.f;
    return base + (c ? c->bass_gain_db : 0.f);
}

static float mode_treble_db(int mode, const nh_ctl_t *c, int sw_on)
{
    if (!sw_on) return 0.f;
    const nahimic_mode_t *m = &nahimic_modes[mode % NAHIMIC_NUM_MODES];
    float base = m->treble_state > 0.5f ? m->treble_gain : 0.f;
    return base + (c ? c->treble_gain_db : 0.f);
}

static float mode_voice_db(int mode, const nh_ctl_t *c, int sw_on)
{
    if (!sw_on) return 0.f;
    const nahimic_mode_t *m = &nahimic_modes[mode % NAHIMIC_NUM_MODES];
    float base = m->voice_state > 0.5f ? m->voice_gain : 0.f;
    return base + (c ? c->voice_gain_db : 0.f);
}

static void eq_target_db(nh_inst_t *s, const nh_params_t *p, float *dst)
{
    (void)s;
    if (p->preset >= 0 && p->preset < NAHIMIC_NUM_PRESETS) {
        for (int i = 0; i < NAHIMIC_NUM_EQ_BANDS; i++)
            dst[i] = nahimic_presets[p->preset].gain_db[i];
        return;
    }
    for (int i = 0; i < NAHIMIC_NUM_EQ_BANDS; i++)
        dst[i] = p->eq_custom[i];
}

static void set_shelf(nh_bq_t *bq, int type, double freq, double gain_db, double s, double fs)
{
    bq->c = nh_bq_design(type, freq, 0, gain_db, s, fs);
}

/* ------------------------------------------------------------- ctl attach */

static void ctl_close(nh_inst_t *s)
{
    if (s->ctl) munmap(s->ctl, sizeof(nh_ctl_t));
    if (s->ctl_fd >= 0) close(s->ctl_fd);
    s->ctl = NULL;
    s->ctl_fd = -1;
}

static void ctl_open(nh_inst_t *s)
{
    ctl_close(s);
    int fd = open(nh_ctl_path(), O_RDWR);
    int created = 0;
    if (fd < 0) {
        fd = open(nh_ctl_path(), O_RDWR | O_CREAT, 0666);
        created = 1;
    }
    if (fd < 0) return;
    struct stat st;
    if (fstat(fd, &st) != 0) { close(fd); return; }
    if ((size_t)st.st_size < sizeof(nh_ctl_t)) {
        if (ftruncate(fd, (off_t)sizeof(nh_ctl_t)) != 0) { close(fd); return; }
        created = 1;
    }
    void *p = mmap(NULL, sizeof(nh_ctl_t), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (p == MAP_FAILED) { close(fd); return; }
    s->ctl = p;
    s->ctl_fd = fd;
    s->ctl_dev = st.st_dev;
    s->ctl_ino = st.st_ino;
    if (created || s->ctl->magic != NH_CTL_MAGIC) nh_ctl_defaults(s->ctl);
    /* the block is not authoritative until a TUI announces itself */

    snprintf(s->ctl->device, NH_NAME_LEN, "%.*s", NH_NAME_LEN - 1, s->hwid);
    s->ctl->num_modes = NAHIMIC_NUM_MODES;
    s->ctl->num_presets = NAHIMIC_NUM_PRESETS;
    for (int i = 0; i < NAHIMIC_NUM_MODES; i++)
        snprintf(s->ctl->mode_name[i], NH_NAME_LEN, "%s", nahimic_mode_names[i]);
    for (int i = 0; i < NAHIMIC_NUM_PRESETS; i++) {
        snprintf(s->ctl->preset_name[i], NH_NAME_LEN, "%s", nahimic_presets[i].name);
        s->ctl->preset_mode[i] = -1;
        for (int m = 0; m < NAHIMIC_NUM_MODES; m++)
            if (!strcmp(nahimic_presets[i].mode, nahimic_mode_names[m])) s->ctl->preset_mode[i] = m;
        for (int b = 0; b < NAHIMIC_NUM_EQ_BANDS; b++)
            s->ctl->preset_gain[i][b] = nahimic_presets[i].gain_db[b];
    }
    s->ctl->alive = 1;
    s->ctl->sample_rate = s->fs;
    s->ctl->hop = s->hop;
}

/* Re-attach if the TUI recreated the object (its inode changes). */
static void ctl_maybe_reopen(nh_inst_t *s)
{
    struct stat st;
    if (stat(nh_ctl_path(), &st) != 0) {
        if (s->ctl) ctl_close(s);
        return;
    }
    if (!s->ctl || st.st_ino != s->ctl_ino) ctl_open(s);
}

/* ------------------------------------------------------------- parameters */


static void read_params(nh_inst_t *s, nh_params_t *p)
{
    memset(p, 0, sizeof(*p));
    if (s->ctl && s->ctl->magic == NH_CTL_MAGIC && s->ctl->tui_attached) {
        p->have = 1;
        p->mode = s->ctl->mode;
        for (int i = 0; i < NH_SW_COUNT; i++) p->sw[i] = s->ctl->sw[i];
        p->preset = s->ctl->eq_preset;
        for (int i = 0; i < NH_MAX_BANDS; i++) p->eq_custom[i] = s->ctl->eq_custom[i];
        p->bass = mode_bass_db(p->mode, s->ctl, p->sw[NH_SW_BASS]);
        p->treble = mode_treble_db(p->mode, s->ctl, p->sw[NH_SW_TREBLE]);
        p->voice = mode_voice_db(p->mode, s->ctl, p->sw[NH_SW_VOICE]);
        {
            const nahimic_mode_t *m = &nahimic_modes[(p->mode >= 0 && p->mode < NAHIMIC_NUM_MODES) ? p->mode : 0];
            p->comp_thr = m->comp_thr;
            p->comp_rate = m->comp_ratio;
            p->comp_ref = m->comp_thr + 12.f;      /* the profiles sit 24 dB apart */
            p->comp_attack = m->comp_attack > 0.f ? m->comp_attack : 0.01f;
            p->comp_release = m->comp_release > 0.f ? m->comp_release : 0.15f;
        }
        p->in_gain = s->ctl->in_gain_db;
        p->out_gain = s->ctl->out_gain_db;
        p->volume = s->ctl->volume;
        p->comp_bands = s->ctl->comp_bands;
        p->spatial_on = s->ctl->sw[NH_SW_SPATIAL];
        p->spatial_angle = s->ctl->spatial_angle;
        p->widen_on = s->ctl->sw[NH_SW_WIDEN];
        p->widen_width = s->ctl->widen_width;
        p->peq_n = s->ctl->peq_count > 10 ? 10 : s->ctl->peq_count;
        for (int i = 0; i < p->peq_n; i++) {
            p->peq_on_slot[i] = s->ctl->peq_on[i];
            p->peq_type[i] = s->ctl->peq_type[i];
            p->peq_freq[i] = s->ctl->peq_freq[i];
            p->peq_gain[i] = s->ctl->peq_gain[i];
            p->peq_q[i] = s->ctl->peq_q[i];
        }
        p->vboost_on = s->ctl->sw[NH_SW_VBOOST];
        p->vboost_db = s->ctl->vboost_db;
        if (!p->sw[NH_SW_EQ]) p->preset = -2; /* forced flat */
        return;
    }
    /* fallback: ini / built-in */
    p->have = 0;
    p->mode = nh_ini_get_int(&s->ini, "mode", 0);
    for (int i = 0; i < NH_SW_COUNT; i++) {
        static const char *keys[NH_SW_COUNT] = { "bypass", "mute", "bass", "treble",
                                                 "voice", "eq", "drc", "protect", "limiter",
                                                 "comp", "spatial", "widen", "vboost", "peq" };
        /* per switch defaults: the stream extras stay off until asked for */
        static const int def_sw[NH_SW_COUNT] = { 0, 0, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0 };
        p->sw[i] = nh_ini_get_int(&s->ini, keys[i], def_sw[i]);
    }
    p->preset = nh_ini_get_int(&s->ini, "eq_preset", -1);
    for (int i = 0; i < NH_MAX_BANDS; i++) {
        char key[16];
        snprintf(key, sizeof key, "eq_band%d", i);
        p->eq_custom[i] = nh_ini_get_float(&s->ini, key, 0.f);
    }
    p->bass = mode_bass_db(p->mode, NULL, p->sw[NH_SW_BASS]);
    p->treble = mode_treble_db(p->mode, NULL, p->sw[NH_SW_TREBLE]);
    p->voice = mode_voice_db(p->mode, NULL, p->sw[NH_SW_VOICE]);
    {
        const nahimic_mode_t *m = &nahimic_modes[(p->mode >= 0 && p->mode < NAHIMIC_NUM_MODES) ? p->mode : 0];
        p->comp_thr = m->comp_thr;
        p->comp_rate = m->comp_ratio;
        p->comp_ref = m->comp_thr + 12.f;
        p->comp_attack = m->comp_attack > 0.f ? m->comp_attack : 0.01f;
        p->comp_release = m->comp_release > 0.f ? m->comp_release : 0.15f;
    }
    p->comp_bands = nh_ini_get_int(&s->ini, "comp_bands", 2);
    p->spatial_on = nh_ini_get_int(&s->ini, "spatial", 0);
    p->spatial_angle = nh_ini_get_float(&s->ini, "spatial_angle", 30.f);
    p->widen_on = nh_ini_get_int(&s->ini, "widen", 0);
    p->widen_width = nh_ini_get_float(&s->ini, "widen_width", 0.5f);
    p->peq_n = 10;
    for (int i = 0; i < 10; i++) {
        char key[16];
        snprintf(key, sizeof key, "peq%d", i + 1);
        const char *spec = nh_ini_get(&s->ini, key, NULL);
        p->peq_on_slot[i] = 0;
        p->peq_type[i] = BQ_PEAK;
        p->peq_freq[i] = 1000.f;
        p->peq_gain[i] = 0.f;
        p->peq_q[i] = 1.f;
        if (!spec || !*spec) continue;
        char type[24] = "";
        float f = 0.f, g = 0.f, q = 1.f;
        if (sscanf(spec, "%23[^,],%f,%f,%f", type, &f, &g, &q) < 3) continue;
        int t = BQ_PEAK;
        if (!strcmp(type, "lpf")) t = BQ_LPF;
        else if (!strcmp(type, "hpf")) t = BQ_HPF;
        else if (!strcmp(type, "bpf")) t = BQ_BPF_PEAK;
        else if (!strcmp(type, "notch")) t = BQ_NOTCH;
        else if (!strcmp(type, "apf")) t = BQ_APF;
        else if (!strcmp(type, "lowshelf")) t = BQ_LOWSHELF;
        else if (!strcmp(type, "highshelf")) t = BQ_HIGHSHELF;
        p->peq_on_slot[i] = 1;
        p->peq_type[i] = t;
        p->peq_freq[i] = f;
        p->peq_gain[i] = g;
        p->peq_q[i] = q;
    }
    p->vboost_on = nh_ini_get_int(&s->ini, "vboost", 0);
    p->vboost_db = nh_ini_get_float(&s->ini, "vboost_db", 6.f);
    p->in_gain = nh_ini_get_float(&s->ini, "in_gain_db", s->prof->dev->master_in_gain);
    p->out_gain = nh_ini_get_float(&s->ini, "out_gain_db", s->prof->dev->master_out_gain);
    p->volume = nh_ini_get_float(&s->ini, "volume", 1.f);
}

static void apply_params(nh_inst_t *s, const nh_params_t *p)
{
    const double fs = s->fs;

    if (p->bass != s->a_bass) {
        for (int ch = 0; ch < 2; ch++)
            set_shelf(&s->bass[ch], BQ_LOWSHELF, s->prof->dev->bass_boost_freq,
                      p->bass, 1.0, fs);
        s->a_bass = p->bass;
    }
    if (p->treble != s->a_treble) {
        /* TrebleBoostFrequencyHz is not pinned by the device profile; the app
         * uses a fixed 8 kHz corner for the stream treble control. */
        for (int ch = 0; ch < 2; ch++)
            set_shelf(&s->treble[ch], BQ_HIGHSHELF, 8000.0, p->treble, 1.0, fs);
        s->a_treble = p->treble;
    }
    if (p->voice != s->a_voice) {
        for (int ch = 0; ch < 2; ch++)
            s->voice[ch].c = nh_bq_design(BQ_PEAK, 2500.0, 1.0, p->voice, 1.0, fs);
        s->a_voice = p->voice;
    }

    float eq_db[NH_MAX_BANDS];
    eq_target_db(s, p, eq_db);
    if (p->preset == -2) memset(eq_db, 0, sizeof eq_db);
    for (int b = 0; b < NAHIMIC_NUM_EQ_BANDS; b++) {
        if (eq_db[b] != s->a_eq[b]) {
            for (int ch = 0; ch < 2; ch++)
                s->eq[b][ch].c = nh_bq_design(BQ_PEAK, nahimic_eq_band_hz[b], 1.4,
                                              eq_db[b], 1.0, fs);
            s->a_eq[b] = eq_db[b];
        }
    }

    if (p->comp_bands != s->a_comp_bands || p->comp_thr != s->a_comp_thr ||
        p->comp_rate != s->a_comp_rate) {
        int bands = p->comp_bands;
        if (bands < 2) bands = 2;
        if (bands > NH_MB_BANDS) bands = NH_MB_BANDS;
        float xo[NH_MB_BANDS - 1] = { p->comp_thr < -100.f ? 200.f : 200.f, 800.f, 3200.f, 8000.f };
        nh_mbcomp_band_t cfg[NH_MB_BANDS];
        for (int b = 0; b < bands; b++) {
            cfg[b] = (nh_mbcomp_band_t){
                .thr_db = p->comp_thr, .ref_db = p->comp_ref, .rate = p->comp_rate,
                .pre_gain_db = 0.f,
                .atk_s = b == 0 ? p->comp_attack : p->comp_attack * 0.5f,
                .rel_s = b == 0 ? p->comp_release : p->comp_release * 0.33f,
            };
        }
        nh_mbcomp_init(&s->comp, s->fs, bands, xo, cfg, 0.f);
        s->comp_ready = 1;
        s->a_comp_bands = p->comp_bands;
        s->a_comp_thr = p->comp_thr;
        s->a_comp_rate = p->comp_rate;
    }

    nh_ramp_set(&s->in_ramp, nh_db_to_lin(p->in_gain), 0.002f);
    for (int k = 0; k < 10; k++) {
        int on = (k < p->peq_n) ? p->peq_on_slot[k] : 0;
        if (on != s->a_peq_on[k] || p->peq_type[k] != s->a_peq_type[k] ||
            p->peq_freq[k] != s->a_peq_freq[k] || p->peq_gain[k] != s->a_peq_gain[k] ||
            p->peq_q[k] != s->a_peq_q[k]) {
            /* an inactive slot is rebuilt as a flat peak so it costs nothing */
            nh_bq_coef_t c = on
                ? nh_bq_design(p->peq_type[k], p->peq_freq[k], p->peq_q[k], p->peq_gain[k], 1.0, s->fs)
                : nh_bq_design(BQ_PEAK, 1000.0, 1.0, 0.0, 1.0, s->fs);
            for (int ch = 0; ch < 2; ch++) s->peq[k][ch].c = c;
            s->a_peq_on[k] = on;
            s->a_peq_type[k] = p->peq_type[k];
            s->a_peq_freq[k] = p->peq_freq[k];
            s->a_peq_gain[k] = p->peq_gain[k];
            s->a_peq_q[k] = p->peq_q[k];
        }
    }
    s->peq_count = 10;

    {
        float out_db = p->out_gain + (p->vboost_on ? p->vboost_db : 0.f);
        nh_ramp_set(&s->out_ramp, nh_db_to_lin(out_db), 0.002f);
    }

    if (p->mode != s->a_mode) {
        s->drc_gr_db = 0.f;
        s->a_mode = p->mode;
    }
    s->a_preset = p->preset;
}

/* ----------------------------------------------------------------- engine */

static void process_hop(nh_inst_t *s)
{
    const int n = s->hop;
    nh_params_t p;
    read_params(s, &p);
    apply_params(s, &p);

    const int mode = (p.mode >= 0 && p.mode < NAHIMIC_NUM_MODES) ? p.mode : 0;
    const int drc_on = p.sw[NH_SW_DRC] && s->prof->dev->drc_state;
    const int prot_on = p.sw[NH_SW_PROTECT] && s->prof->dev->atten_state;
    const int lim_on = p.sw[NH_SW_LIMITER] && s->prof->dev->limiter_state;
    const int comp_on = p.sw[NH_SW_COMP] && nahimic_modes[mode].comp_state > 0.5f;
    const int peq_on = p.sw[NH_SW_PEQ];
    const int spatial_on = p.spatial_on && s->spatial_ready;
    const nahimic_mode_t *scene = &nahimic_modes[mode];
    const int matrix = s->speaker && !spatial_on && !p.sw[NH_SW_MUTE] && !p.sw[NH_SW_BYPASS] &&
        (s->speaker_follow_widen ? p.widen_on : (scene->spksurround && scene->upmix));
    const int widen_on = p.widen_on && !matrix;
    if (getenv("NAHIMIC_DEBUG_COMP")) {
        static int once;
        if (!once) {
            once = 1;
            fprintf(stderr, "comp debug: sw=%d mode=%d state=%.0f bands=%d thr=%.1f rate=%.2f ready=%d on=%d\n",
                    p.sw[NH_SW_COMP], mode, nahimic_modes[mode].comp_state, p.comp_bands,
                    p.comp_thr, p.comp_rate, s->comp_ready, comp_on);
        }
    }
    const float mute = p.sw[NH_SW_MUTE] ? 0.f : 1.f;
    s->bypass_flag = p.sw[NH_SW_BYPASS];

    /* volume dependent bass enhancement: corner slides from freq_max at zero
     * volume to freq_thr at the threshold, gain scales with the same ratio */
    if (s->prof->dev->bass_enh_state) {
        float thr = s->prof->dev->bass_enh_vol_thr > 0.f ? s->prof->dev->bass_enh_vol_thr : 0.15f;
        float k = thr > 0.f ? (thr - p.volume) / thr : 0.f;
        if (k < 0.f) k = 0.f;
        if (k > 1.f) k = 1.f;
        float gain_db = s->prof->dev->bass_enh_gain_db * k;
        float freq = s->prof->dev->bass_enh_freq_max +
                     (s->prof->dev->bass_enh_freq_thr - s->prof->dev->bass_enh_freq_max) * k;
        if (fabsf(gain_db - s->a_bass_dyn) > 0.01f) {
            for (int ch = 0; ch < 2; ch++)
                set_shelf(&s->bass_dyn[ch], BQ_LOWSHELF, freq, gain_db, 0.9, s->fs);
            s->a_bass_dyn = gain_db;
        }
    } else if (s->a_bass_dyn != 0.f) {
        for (int ch = 0; ch < 2; ch++)
            set_shelf(&s->bass_dyn[ch], BQ_LOWSHELF, s->prof->dev->bass_enh_freq_max, 0.0, 0.9, s->fs);
        s->a_bass_dyn = 0.f;
    }

    /* 1. static chain: gain, parametric correction, widening, shelves, EQ */
    for (int j = 0; j < n; j++) {
        float gl = nh_ramp_next(&s->in_ramp) * mute;
        float xl = s->inb[0][j] * gl;
        float xr = s->inb[1][j] * gl;

        if (peq_on) {
            for (int k = 0; k < s->peq_count; k++) {
                xl = nh_bq_run(&s->peq[k][0], xl);
                xr = nh_bq_run(&s->peq[k][1], xr);
            }
        }

        if (widen_on) {
            /* mid/side: only the band limited side signal is boosted, so mono
             * content and the bass stay put */
            float m = 0.5f * (xl + xr);
            float sd = 0.5f * (xl - xr);
            float band = nh_bq_run(&s->widen_hp[0], sd);
            band = nh_bq_run(&s->widen_lp[0], band);
            float sw = sd + p.widen_width * band;
            xl = m + sw;
            xr = m - sw;
        }

        s->pre[0][j] = xl;
        s->pre[1][j] = xr;
    }

    if (matrix) {
        if (!s->speaker_active) nh_speaker_reset(s->speaker);
        nh_speaker_run(s->speaker, s->pre[0], s->pre[1], s->room[mode]);
    }
    s->speaker_active = matrix;

    for (int j = 0; j < n; j++) {
        for (int ch = 0; ch < 2; ch++) {
            float x = s->pre[ch][j];
            x = nh_bq_run(&s->bass[ch], x);
            x = nh_bq_run(&s->treble[ch], x);
            x = nh_bq_run(&s->voice[ch], x);
            s->pre[ch][j] = x;
        }
        if (comp_on && s->comp_ready) {
            /* the compressor is stereo linked and needs both channels */
            float cl = s->pre[0][j], cr = s->pre[1][j];
            nh_mbcomp_run(&s->comp, &cl, &cr);
            s->pre[0][j] = cl;
            s->pre[1][j] = cr;
        }
        for (int ch = 0; ch < 2; ch++) {
            float x = s->pre[ch][j];
            for (int b = 0; b < NAHIMIC_NUM_EQ_BANDS; b++)
                x = nh_bq_run(&s->eq[b][ch], x);
            s->pre[ch][j] = x;
        }
    }

    /* 2. device optimisation FIR, 2048 taps, partitioned convolution. Skipped
     * when virtualising: it corrects a speaker, not a headphone. */
    if (s->prof->dev->use_fir && !spatial_on) {
        nh_conv_run(&s->conv[0], s->pre[0], s->pre[0]);
        nh_conv_run(&s->conv[1], s->pre[1], s->pre[1]);
    }

    if (spatial_on) {
        if (fabsf(p.spatial_angle - s->a_spatial_angle) > 0.01f) {
            /* rebuild the placement when the virtual speaker angle moves */
            nh_spatial_cfg_t sc = s->spatial.cfg;
            sc.speaker_azimuth[0] = p.spatial_angle;
            sc.speaker_azimuth[1] = -p.spatial_angle;
            nh_spatial_free(&s->spatial);
            if (nh_spatial_init(&s->spatial, s->fs, n, &sc, &s->hrir) == 0) {
                s->spatial_ready = 1;
                s->a_spatial_angle = p.spatial_angle;
            } else {
                s->spatial_ready = 0;
            }
        }
        if (s->spatial_ready) nh_spatial_run(&s->spatial, s->pre[0], s->pre[1]);
    }

    /* 3. two band dynamic control, then the output gain */
    if (drc_on && s->drc_ready) {
        for (int j = 0; j < n; j++) {
            float xl = s->pre[0][j], xr = s->pre[1][j];
            nh_drc_run(&s->drc, &xl, &xr);
            s->pre[0][j] = xl;
            s->pre[1][j] = xr;
        }
    }

    for (int j = 0; j < n; j++) {
        float g = nh_ramp_next(&s->out_ramp);
        for (int ch = 0; ch < 2; ch++) {
            float x = s->pre[ch][j] * g;
            if (s->a_bass_dyn != 0.f) x = nh_bq_run(&s->bass_dyn[ch], x);
            s->pre[ch][j] = x;
        }
    }

    /* 4. eighteen band spectral protection, then the limiter and clipper */
    if (prot_on && s->prot_ready) nh_prot_run(&s->prot, s->pre[0], s->pre[1]);

    for (int j = 0; j < n; j++) {
        float xl = s->pre[0][j], xr = s->pre[1][j];
        /* lookahead peak limiter, stereo linked */
        float pk = fmaxf(fabsf(xl), fabsf(xr));
        float want = pk > LIMIT_CEIL ? LIMIT_CEIL / pk : 1.f;
        if (want < s->lim_gain) s->lim_gain = want;
        else s->lim_gain += (want - s->lim_gain) * s->lim_rel;

        s->la[0][s->la_pos] = xl;
        s->la[1][s->la_pos] = xr;
        int rd = (s->la_pos + 1) % LOOKAHEAD;
        float yl = s->la[0][rd], yr = s->la[1][rd];
        s->la_pos = rd;

        if (lim_on) { yl *= s->lim_gain; yr *= s->lim_gain; }
        /* clipper, always last */
        if (yl > 1.f) yl = 1.f; else if (yl < -1.f) yl = -1.f;
        if (yr > 1.f) yr = 1.f; else if (yr < -1.f) yr = -1.f;
        s->outb[0][j] = yl;
        s->outb[1][j] = yr;
    }

    /* meters */
    for (int ch = 0; ch < 2; ch++) {
        float pk = 0.f, sum = 0.f;
        for (int j = 0; j < n; j++) {
            float a = fabsf(s->outb[ch][j]);
            if (a > pk) pk = a;
            sum += s->outb[ch][j] * s->outb[ch][j];
        }
        s->peak[ch] = pk;
        s->rms[ch] = sqrtf(sum / (float)n);
    }
    if (s->ctl && s->ctl->magic == NH_CTL_MAGIC) {
        s->ctl->meter_peak_l = s->peak[0];
        s->ctl->meter_peak_r = s->peak[1];
        s->ctl->meter_rms_l = s->rms[0];
        s->ctl->meter_rms_r = s->rms[1];
        s->ctl->meter_gr_db = s->drc_ready ? nh_drc_worst_db(&s->drc) : 0.f;
        s->ctl->meter_prot_db = s->prot_ready ? nh_prot_worst_db(&s->prot) : 0.f;
        s->ctl->alive = 1;
    }
    (void)mode;
}

/* ------------------------------------------------------------ LADSPA glue */

static void *nh_instantiate(const LADSPA_Descriptor *d, unsigned long fs)
{
    (void)d;
    nh_inst_t *s = calloc(1, sizeof(*s));
    if (!s) return NULL;
    s->fs = (float)fs;
    s->hop = HOP;
    s->ctl_fd = -1;

    /* pick the tuning profile: env override, else this machine's codec
     * subsystem, else the built-in default */
    s->prof = nh_device_select(s->hwid, sizeof s->hwid);
    if (!s->prof) { free(s); return NULL; }

    nh_ini_init(&s->ini);
    nh_ini_load(&s->ini, nh_config_path());

    /* protection thresholds: profile table low band plus two defaults */
    float lo = -6.f;
    int seen = 0;
    for (int i = 0; i < 7 && i < s->prof->atten_bands; i++) {
        if (s->prof->atten_threshold_db[i] < 0.f) {
            if (!seen || s->prof->atten_threshold_db[i] > lo) lo = s->prof->atten_threshold_db[i];
            seen = 1;
        }
    }
    s->prot_thr[0] = nh_ini_get_float(&s->ini, "protect_low_db", lo);
    s->prot_thr[1] = nh_ini_get_float(&s->ini, "protect_mid_db", -2.f);
    s->prot_thr[2] = nh_ini_get_float(&s->ini, "protect_high_db", -1.f);

    s->lim_rel = (float)(1.0 - exp(-1.0 / (0.1 * (double)fs)));
    s->lim_gain = 1.f;

    for (int ch = 0; ch < 2; ch++) {
        if (nh_conv_init(&s->conv[ch], ch ? s->prof->fir_right : s->prof->fir_left,
                         NAHIMIC_FIR_TAPS, HOP) != 0)
            goto fail;
    }
    {
        /* the HRTF set: env override, then the installed path, then the repo */
        const char *hrir_path = getenv("NAHIMIC_HRIR");
        char fallback[512];
        if (!hrir_path) {
            const char *xdg = getenv("XDG_DATA_HOME");
            const char *home = getenv("HOME");
            char base[400];
            if (xdg && *xdg) snprintf(base, sizeof base, "%s", xdg);
            else snprintf(base, sizeof base, "%s/.local/share", home ? home : ".");
            snprintf(fallback, sizeof fallback, "%s/nahimic-linux/hrir/listen1048.bin", base);
            if (nh_hrir_load(&s->hrir, fallback) != 0)
                nh_hrir_load(&s->hrir, "data/hrir/listen1048.bin");
        } else {
            nh_hrir_load(&s->hrir, hrir_path);
        }
        if (s->hrir.data) {
            nh_spatial_cfg_t sc;
            memset(&sc, 0, sizeof sc);
            sc.enabled = 1;
            sc.center_gain = nh_ini_get_float(&s->ini, "spatial_center", 0.4f);
            sc.side_gain = nh_ini_get_float(&s->ini, "spatial_side", 0.5f);
            sc.rear_gain = nh_ini_get_float(&s->ini, "spatial_rear", 0.2f);
            sc.lfe_gain = nh_ini_get_float(&s->ini, "spatial_lfe", 0.f);
            sc.rear_delay_ms = nh_ini_get_float(&s->ini, "spatial_rear_delay_ms", 12.f);
            sc.output_gain = nh_ini_get_float(&s->ini, "spatial_gain", 0.45f);
            float angle = nh_ini_get_float(&s->ini, "spatial_angle", 30.f);
            sc.speaker_azimuth[0] = angle;
            sc.speaker_azimuth[1] = -angle;
            sc.speaker_azimuth[2] = 0.f;
            sc.speaker_azimuth[3] = 0.f;
            sc.speaker_azimuth[4] = 110.f;
            sc.speaker_azimuth[5] = -110.f;
            sc.speaker_azimuth[6] = 150.f;
            sc.speaker_azimuth[7] = -150.f;
            if (nh_spatial_init(&s->spatial, s->fs, HOP, &sc, &s->hrir) == 0) {
                s->spatial_ready = 1;
                s->a_spatial_angle = angle;
            }
        }
    }

    {
        nh_drc_cfg_t dc;
        memset(&dc, 0, sizeof dc);
        dc.threshold_db = s->prof->dev->drc_threshold_db;
        dc.rate = s->prof->dev->drc_rate;
        dc.output_gain_db = s->prof->dev->drc_output_gain_db;
        dc.low_attack_s = s->prof->dev->drc_attack_s > 0.f ? s->prof->dev->drc_attack_s : 0.01f;
        dc.low_release_s = s->prof->dev->drc_release_s > 0.f ? s->prof->dev->drc_release_s : 0.2f;
        dc.xover_hz = s->prof->dev->limiter1_freq > 0.f ? s->prof->dev->limiter1_freq : 250.f;
        dc.short_attack_s = nh_ini_get_float(&s->ini, "drc_short_attack_s", 0.001f);
        dc.short_release_s = nh_ini_get_float(&s->ini, "drc_short_release_s", 0.05f);
        dc.mid_attack_s = nh_ini_get_float(&s->ini, "drc_mid_attack_s", 0.01f);
        dc.mid_release_s = nh_ini_get_float(&s->ini, "drc_mid_release_s", 0.15f);
        dc.long_attack_s = nh_ini_get_float(&s->ini, "drc_long_attack_s", 0.1f);
        dc.long_release_s = nh_ini_get_float(&s->ini, "drc_long_release_s", 1.0f);
        nh_drc_init(&s->drc, s->fs, &dc);
        s->drc_ready = 1;
    }

    {
        nh_prot_cfg_t pc;
        memset(&pc, 0, sizeof pc);
        for (int b = 0; b < NH_PROT_BANDS; b++) {
            pc.threshold_db[b] = (b < s->prof->atten_bands)
                ? s->prof->atten_threshold_db[b] : 0.f;
        }
        pc.max_atten_db = nh_ini_get_float(&s->ini, "protect_max_db", 24.f);
        pc.attack_s = nh_ini_get_float(&s->ini, "protect_attack_s", 0.002f);
        pc.release_s = nh_ini_get_float(&s->ini, "protect_release_s", 0.2f);
        pc.stereo_reduction = s->prof->dev->atten_stereo;
        if (nh_prot_init(&s->prot, s->fs, HOP, &pc) == 0) s->prot_ready = 1;
    }

    nh_env_init(&s->drc_env, s->prof->dev->drc_attack_s, s->prof->dev->drc_release_s, s->fs);
    for (int b = 0; b < 3; b++) nh_env_init(&s->prot_env[b], 0.005f, 0.08f, s->fs);

    /* force a full parameter application on the first hop */
    s->a_bass = s->a_treble = s->a_voice = 1e9f;
    s->a_comp_thr = s->a_comp_rate = 1e9f;
    s->a_comp_bands = -1;
    for (int k = 0; k < 10; k++) { s->a_peq_on[k] = -1; s->a_peq_type[k] = -1; }
    for (int i = 0; i < NH_MAX_BANDS; i++) s->a_eq[i] = 1e9f;
    s->a_mode = -1;

    s->in_ramp.current = s->in_ramp.target = 1.f;
    s->out_ramp.current = s->out_ramp.target = 1.f;

    const char *path = getenv("NAHIMIC_SPEAKER_MATRIX");
    if (path && *path && !strcmp(s->hwid, s->prof->hwid)) {
        s->speaker = nh_speaker_load(path, s->hwid, fs);
        if (s->speaker) {
            s->speaker_follow_widen = nh_ini_get_int(&s->ini, "speaker_follow_widen", 0);
            for (int i = 0; i < NAHIMIC_NUM_MODES; i++) {
                const nahimic_mode_t *m = &nahimic_modes[i];
                /* The room IR already includes the calibration gain. */
                float delta = m->reverb_gain - s->speaker->reference_db;
                if (m->reverb && isfinite(delta))
                    s->room[i] = powf(10.f, fminf(delta, 12.f) / 20.f);
            }
        }
    }
    ctl_open(s);
    return s;

fail:
    for (int ch = 0; ch < 2; ch++) nh_conv_free(&s->conv[ch]);
    free(s);
    return NULL;
}

static void nh_connect_port(LADSPA_Handle h, unsigned long port, float *data)
{
    nh_inst_t *s = h;
    switch (port) {
    case 0: s->in[0] = data; break;
    case 1: s->in[1] = data; break;
    case 2: s->out[0] = data; break;
    case 3: s->out[1] = data; break;
    default: break;
    }
}

static void nh_activate(LADSPA_Handle h)
{
    nh_inst_t *s = h;
    s->speaker_active = 0;
    s->fill = 0;
    s->la_pos = 0;
    s->lim_gain = 1.f;
    memset(s->la, 0, sizeof s->la);
    for (int ch = 0; ch < 2; ch++) {
        nh_conv_reset(&s->conv[ch]);
        nh_bq_reset(&s->bass[ch]);
        nh_bq_reset(&s->treble[ch]);
        nh_bq_reset(&s->voice[ch]);
        for (int b = 0; b < NH_MAX_BANDS; b++) nh_bq_reset(&s->eq[b][ch]);

        nh_bq_reset(&s->bass_dyn[ch]);
        nh_bq_reset(&s->widen_hp[ch]);
        nh_bq_reset(&s->widen_lp[ch]);
        for (int k = 0; k < 10; k++) nh_bq_reset(&s->peq[k][ch]);
    }
    if (s->comp_ready) nh_mbcomp_reset(&s->comp);
    if (s->prot_ready) nh_prot_reset(&s->prot);
    if (s->drc_ready) nh_drc_reset(&s->drc);
}

static void nh_run(LADSPA_Handle h, unsigned long n)
{
    nh_inst_t *s = h;
    if (!s->out[0] || !s->out[1]) return;
    /* a null input pointer means the host wants silence on that port */
    static float zeros[HOP];
    const float *il = s->in[0] ? s->in[0] : zeros;
    const float *ir = s->in[1] ? s->in[1] : zeros;
    const int bypass = s->bypass_flag;

    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);

    for (unsigned long i = 0; i < n; i++) {
        if (s->fill == s->hop) {
            process_hop(s);
            s->fill = 0;
            if (++s->hops_since_check >= 64) {
                /* periodic shared-memory health check */
                ctl_maybe_reopen(s);
                s->hops_since_check = 0;
            }
        }
        if (bypass) {
            s->out[0][i] = il[i];
            s->out[1][i] = ir[i];
        } else {
            s->out[0][i] = s->outb[0][s->fill];
            s->out[1][i] = s->outb[1][s->fill];
        }
        s->inb[0][s->fill] = il[i];
        s->inb[1][s->fill] = ir[i];
        s->fill++;
    }

    clock_gettime(CLOCK_MONOTONIC, &t1);
    double dt = (double)(t1.tv_sec - t0.tv_sec) + 1e-9 * (double)(t1.tv_nsec - t0.tv_nsec);
    if (!s->have_win) {
        s->cpu_win_start = t1;
        s->have_win = 1;
        s->cpu_acc = 0.0;
    }
    s->cpu_acc += dt;
    double wall = (double)(t1.tv_sec - s->cpu_win_start.tv_sec) +
                  1e-9 * (double)(t1.tv_nsec - s->cpu_win_start.tv_nsec);
    if (wall > 0.25) {
        if (s->ctl && s->ctl->magic == NH_CTL_MAGIC)
            s->ctl->cpu_load = (float)(s->cpu_acc / wall > 1.0 ? 1.0 : s->cpu_acc / wall);
        s->cpu_win_start = t1;
        s->cpu_acc = 0.0;
    }
}

static void nh_cleanup(LADSPA_Handle h)
{
    nh_inst_t *s = h;
    if (!s) return;
    if (s->ctl) s->ctl->alive = 0;
    ctl_close(s);
    nh_speaker_free(s->speaker);
    for (int ch = 0; ch < 2; ch++) nh_conv_free(&s->conv[ch]);
    if (s->prot_ready) nh_prot_free(&s->prot);
    if (s->spatial_ready) nh_spatial_free(&s->spatial);
    nh_hrir_free(&s->hrir);
    nh_ini_free(&s->ini);
    free(s);
}

__attribute__((visibility("default")))
const LADSPA_Descriptor *ladspa_descriptor(unsigned long index)
{
    return index == 0 ? &nh_descriptor : NULL;
}
