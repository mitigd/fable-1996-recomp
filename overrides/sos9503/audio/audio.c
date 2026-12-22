/* Native SDL3 audio backend replacing Fable's SOS9503 DIGI usage.
 *
 * Fable's sample descriptor layout (copied/recovered from SOS9503):
 *   +0x00 data pointer (also refilled by the +0x60 end/refill callback)
 *   +0x10 length in bytes
 *   +0x20 arbitrary game channel id (preserved for callbacks)
 *   +0x30 packed volume pair: low16 left, high16 right (0..0x7fff)
 *   +0x34 loop count: -1 infinite, 0 end, >0 extra loops
 *   +0x38 sample rate (Hz)
 *   +0x3c bits per sample (8 or 16)
 *   +0x40 channels (1 or 2)
 *   +0x44 bit 0x8000 => unsigned 8-bit samples
 *   +0x48 pan (0x8000 center)
 *   +0x60 end/refill callback (called with descriptor pointer on guest thread)
 *   +0x64 stop/completed callback (called with descriptor pointer on guest thread)
 */
#include "overrides.h"
#include <SDL3/SDL.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

extern uint32_t win32_guest_alloc(Ctx *c, uint32_t sz);

#define SAMPLE_HANDLES 128
#define SAMPLE_MIX_RATE 44100

typedef struct NativeSample {
    int used;
    int active;
    int done;
    uint32_t handle;
    uint32_t desc;
    uint32_t data;
    uint32_t len;
    uint32_t rate;
    uint32_t bits;
    uint32_t channels;
    int is_unsigned;
    int32_t loop_count;
    uint32_t vol_l, vol_r, pan;
    uint32_t cb_end, cb_stop;
    double pos;
    uint64_t frames;
    uint32_t next_data, next_len;
    uint64_t next_frames;
    int have_next;
    int refill_requested;
    int pending_end;
    int pending_stop;
    int cb_delivered;
    /* Host copies of the playing chunk (bufs[cur]) and the queued one
     * (bufs[cur^1]): the game refills its own buffer as soon as the refill
     * callback hands it back, while we may still be mixing its tail. */
    uint8_t *bufs[2];
    uint32_t caps[2];
    int cur;
    /* Guest-side copy of the descriptor, as SOS keeps its own sample struct:
     * the game's callbacks write data=0/len=0 into what they are handed at
     * stream end, which must not clobber the game's own buffer pointer. */
    uint32_t shadow;
    /* FL_LOG diagnostics: output level at chunk switches. */
    double last_l;
    int sw_pending;     /* switched chunk; next mixed frame gives the jump */
    int sw_ready;       /* jump measured, guest thread logs it */
    double sw_from, sw_to;
} NativeSample;
#define SHADOW_SIZE 0xfc

static NativeSample g_samples[SAMPLE_HANDLES];
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static SDL_AudioStream *g_dev = NULL;
static uint8_t *g_mem = NULL;
static uint32_t g_memsz = 0;
static int g_log = -1;
static int g_next_handle = 1;

static int audio_log_on(void) {
    if (g_log < 0) g_log = getenv("FL_LOG") != NULL;
    return g_log;
}

static int valid_guest(uint32_t addr, uint32_t len) {
    if (!g_mem || addr < LOW || addr >= g_memsz) return 0;
    return len <= g_memsz - addr;
}

/* Copy a guest chunk into s->bufs[slot]; caller holds g_lock. Only the guest
 * thread calls this, and never on the slot the mixer is reading. */
static int load_chunk_locked(NativeSample *s, int slot, uint32_t data, uint32_t len) {
    if (!valid_guest(data, len) || !len) return 0;
    if (s->caps[slot] < len) {
        uint8_t *nb = realloc(s->bufs[slot], len);
        if (!nb) return 0;
        s->bufs[slot] = nb;
        s->caps[slot] = len;
    }
    memcpy(s->bufs[slot], g_mem + data, len);
    return 1;
}

/* Fable's last PRESENT.IMX audio record is 19328 bytes of audio, then the
 * source WAV's RIFF "LIST....INFO" block (Sound Forge metadata) and 0x00
 * padding up to the record's 22050 bytes. Played as unsigned 8-bit, 0x00 is
 * full negative: a loud thump as the movie ends. Silence from the LIST block
 * on; the chunk keeps its length so stream timing is unchanged. */
static void silence_riff_tail(uint8_t *p, uint32_t len, uint32_t bits, int is_unsigned) {
    if (len < 12) return;
    for (uint32_t i = 0; i + 12 <= len; ++i) {
        if (p[i] != 'L' || memcmp(p + i, "LIST", 4) || memcmp(p + i + 8, "INFO", 4)) continue;
        if (bits == 16) i &= ~1u;
        memset(p + i, bits == 8 && is_unsigned ? 0x80 : 0x00, len - i);
        if (audio_log_on())
            fprintf(stderr, "[Fable/native audio] silenced RIFF LIST tail at +%u of %u bytes\n", i, len);
        return;
    }
}

static void call_guest_callback(Ctx *c, uint32_t target, uint32_t desc) {
    if (!c || !target || target < LOW || target >= c->memsz) return;
    uint32_t saved[8];
    memcpy(saved, c->r, sizeof saved);
    uint32_t arg = desc;
    fl_call_at(c, target, 1, &arg);
    memcpy(c->r, saved, sizeof saved);
}

static void release_sample_locked(NativeSample *s) {
    s->active = 0;
    s->done = 1;
    s->have_next = 0;
    s->refill_requested = 0;
    if (s->cb_stop && !s->cb_delivered) {
        s->pending_stop = 1;
    } else {
        s->used = 0;
    }
}

/* Audio callback: mix all active samples into the SDL output buffer. */
static void audio_mix(int16_t *out, int len) {
    int out_frames = len / 4; /* stereo S16 */
    if (out_frames <= 0) return;
    if (out_frames > 4096) out_frames = 4096;
    double acc_l[4096], acc_r[4096];
    memset(acc_l, 0, sizeof(double) * (size_t)out_frames);
    memset(acc_r, 0, sizeof(double) * (size_t)out_frames);

    pthread_mutex_lock(&g_lock);
    int active_count = 0;
    for (int h = 1; h < SAMPLE_HANDLES; ++h) {
        NativeSample *s = &g_samples[h];
        if (!s->used || !s->active || !g_mem) continue;
        ++active_count;
        if (s->frames == 0) continue;
        uint32_t bits = s->bits ? s->bits : 8;
        uint32_t ch = s->channels ? s->channels : 1;
        uint32_t frame_bytes = (bits / 8u) * ch;
        if ((bits != 8 && bits != 16) || ch < 1 || ch > 2 || !frame_bytes) continue;
        if (!s->bufs[s->cur]) { release_sample_locked(s); continue; }

        double step = (double)(s->rate ? s->rate : SAMPLE_MIX_RATE) / (double)SAMPLE_MIX_RATE;
        double pan = (double)s->pan / 65535.0;
        double gl = 1.0, gr = 1.0;
        if (s->pan != 0x8000u) {
            if (pan < 0.5) gl = pan * 2.0;
            else if (pan > 0.5) gr = (1.0 - pan) * 2.0;
        }
        gl *= (double)s->vol_l / 32768.0;
        gr *= (double)s->vol_r / 32768.0;
        /* SOS calls the refill callback when its mixer reaches the end of the
         * data, only a little ahead of what is audible. Fable's IMX player
         * (0x429ab1) queues the next chunk shortly before then, and its
         * callback (0x428d90) flips its double buffer even when that chunk is
         * not there yet, returning nothing and ending the stream; the chunk it
         * queues next is lost and the music stays silent until the player
         * restarts it. So ask only ~60 ms early: enough to cover the hop to
         * the guest thread (sosDIGIUserService on WM_TIMER), no earlier. */
        uint64_t trigger = (uint64_t)s->rate * 60u / 1000u;
        if (trigger > s->frames / 4u) trigger = s->frames / 4u;
        if (trigger < 256u) trigger = 256u;
        if (s->cb_end && !s->have_next && !s->refill_requested &&
            s->frames > trigger && (s->frames - (uint64_t)s->pos) <= trigger) {
            s->refill_requested = 1;
            s->pending_end = 1;
        }

        for (int i = 0; i < out_frames; ++i) {
            while (s->pos >= (double)s->frames) {
                if (s->have_next) {
                    double over = s->pos - (double)s->frames;
                    s->cur ^= 1;
                    s->sw_pending = 1;
                    s->sw_from = s->last_l;
                    s->data = s->next_data;
                    s->len = s->next_len;
                    s->frames = s->next_frames;
                    s->pos = over;
                    s->have_next = 0;
                    s->refill_requested = 0;
                    s->active = 1;
                    s->done = 0;
                    continue;
                }
                if (s->loop_count < 0) {
                    s->pos -= (double)s->frames;
                } else if (s->loop_count > 0) {
                    s->loop_count--;
                    s->pos -= (double)s->frames;
                } else {
                    s->active = 0;
                    s->done = 1;
                    if (s->cb_end && !s->refill_requested) {
                        s->refill_requested = 1;
                        s->pending_end = 1;
                    } else if (s->pending_end) {
                        /* refill callback still to run on the guest thread */
                    } else if (s->cb_stop && !s->cb_delivered) {
                        s->pending_stop = 1;
                    } else {
                        s->used = 0; /* stream finished: callback had no more data */
                    }
                    break;
                }
            }
            if (!s->active) break;
            const uint8_t *base = s->bufs[s->cur];
            uint64_t frame = (uint64_t)s->pos;
            if (frame >= s->frames) { s->pos = 0; frame = 0; }
            const uint8_t *p = base + frame * frame_bytes;
            double l = 0.0, r = 0.0;
            if (bits == 8) {
                if (ch == 1) {
                    int v = s->is_unsigned ? ((int)p[0] - 128) : (int)(int8_t)p[0];
                    l = r = (double)v / 128.0;
                } else {
                    int vl = s->is_unsigned ? ((int)p[0] - 128) : (int)(int8_t)p[0];
                    int vr = s->is_unsigned ? ((int)p[1] - 128) : (int)(int8_t)p[1];
                    l = (double)vl / 128.0;
                    r = (double)vr / 128.0;
                }
            } else {
                int16_t sl, sr;
                memcpy(&sl, p, 2);
                if (ch == 1) sr = sl;
                else memcpy(&sr, p + 2, 2);
                l = (double)sl / 32768.0;
                r = (double)sr / 32768.0;
            }
            if (s->sw_pending) {
                s->sw_pending = 0;
                s->sw_to = l;
                s->sw_ready = 1;
            }
            s->last_l = l;
            acc_l[i] += l * gl;
            acc_r[i] += r * gr;
            s->pos += step;
        }
    }
    static int mix_logs = 0;
    if (audio_log_on() && active_count > 0 && mix_logs < 8) {
        ++mix_logs;
        int h0 = -1;
        for (int h = 1; h < SAMPLE_HANDLES; ++h)
            if (g_samples[h].used && g_samples[h].active) { h0 = h; break; }
        if (h0 > 0) {
            NativeSample *s = &g_samples[h0];
            fprintf(stderr, "[Fable/native audio] mix active=%d h=%d data=0x%x len=%u rate=%u bits=%u ch=%u pos=%.0f\n",
                    active_count, h0, s->data, s->len, s->rate, s->bits, s->channels, s->pos);
        }
    }
    pthread_mutex_unlock(&g_lock);

    for (int i = 0; i < out_frames; ++i) {
        double l = acc_l[i], r = acc_r[i];
        if (l > 1.0) l = 1.0; else if (l < -1.0) l = -1.0;
        if (r > 1.0) r = 1.0; else if (r < -1.0) r = -1.0;
        out[i * 2 + 0] = (int16_t)(l * 32767.0);
        out[i * 2 + 1] = (int16_t)(r * 32767.0);
    }
}

/* SDL's device thread asks for more data; mix 1024-frame chunks into the stream. */
static void SDLCALL audio_callback(void *userdata, SDL_AudioStream *stream, int additional, int total) {
    static int16_t buf[1024 * 2];
    (void)userdata; (void)total;
    while (additional > 0) {
        audio_mix(buf, (int)sizeof buf);
        SDL_PutAudioStreamData(stream, buf, (int)sizeof buf);
        additional -= (int)sizeof buf;
    }
}

static int ensure_audio(Ctx *c) {
    if (c) { g_mem = c->mem; g_memsz = c->memsz; }
    if (g_dev) return 1;
    if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) return 0;
    SDL_SetHint(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES, "1024");
    const SDL_AudioSpec spec = {SDL_AUDIO_S16, 2, SAMPLE_MIX_RATE};
    g_dev = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, audio_callback, NULL);
    if (!g_dev) {
        fprintf(stderr, "[Fable/native audio] SDL_OpenAudioDeviceStream failed: %s\n", SDL_GetError());
        return 0;
    }
    SDL_ResumeAudioStreamDevice(g_dev);
    if (audio_log_on()) fprintf(stderr, "[Fable/native audio] SDL stream opened %d Hz, 2 ch, S16\n", SAMPLE_MIX_RATE);
    return 1;
}

/* FL_LOG fingerprint of a chunk: first bytes and an FNV-1a hash, so a log
 * line can be matched to its offset in the source WAV/IMX offline. */
static void chunk_sig(const uint8_t *p, uint32_t len, char out[64]) {
    uint32_t h = 2166136261u;
    for (uint32_t i = 0; i < len; ++i) h = (h ^ p[i]) * 16777619u;
    int n = 0;
    for (uint32_t i = 0; i < 8 && i < len; ++i) n += snprintf(out + n, 64 - (size_t)n, "%02x", p[i]);
    snprintf(out + n, 64 - (size_t)n, " fnv=%08x", h);
}

static void log_switches(void) {
    if (!audio_log_on()) return;
    pthread_mutex_lock(&g_lock);
    for (int h = 1; h < SAMPLE_HANDLES; ++h) {
        NativeSample *s = &g_samples[h];
        if (!s->sw_ready) continue;
        s->sw_ready = 0;
        double jump = s->sw_to - s->sw_from;
        fprintf(stderr, "[Fable/native audio] switch h=%d t=%llums level %.3f -> %.3f (jump %.3f)%s\n",
                h, (unsigned long long)SDL_GetTicks(), s->sw_from, s->sw_to, jump,
                (jump > 0.25 || jump < -0.25) ? " DISCONTINUITY" : "");
    }
    pthread_mutex_unlock(&g_lock);
}

static void process_pending(Ctx *c) {
    log_switches();
    for (;;) {
        int idx = -1, kind = 0;
        NativeSample snap;
        pthread_mutex_lock(&g_lock);
        for (int h = 1; h < SAMPLE_HANDLES; ++h) {
            NativeSample *s = &g_samples[h];
            if (!s->used) continue;
            if (s->pending_end) { idx = h; kind = 1; s->pending_end = 0; break; }
            if (s->pending_stop) { idx = h; kind = 2; s->pending_stop = 0; s->cb_delivered = 1; break; }
        }
        if (idx >= 0) snap = g_samples[idx];
        pthread_mutex_unlock(&g_lock);
        if (idx < 0) break;

        if (kind == 1) {
            if (snap.cb_end) call_guest_callback(c, snap.cb_end, snap.shadow);
            uint32_t data = valid_guest(snap.shadow, 0x14) ? ld(c, snap.shadow + 0x00, 4) : 0;
            uint32_t len  = valid_guest(snap.shadow, 0x14) ? ld(c, snap.shadow + 0x10, 4) : 0;
            pthread_mutex_lock(&g_lock);
            NativeSample *s = &g_samples[idx];
            if (s->used) {
                uint32_t bits = s->bits ? s->bits : 8;
                uint32_t ch = s->channels ? s->channels : 1;
                uint32_t frame_bytes = (bits / 8u) * ch;
                int valid_next = data && len && frame_bytes &&
                                 load_chunk_locked(s, s->cur ^ 1, data, len);
                if (valid_next) silence_riff_tail(s->bufs[s->cur ^ 1], len, bits, s->is_unsigned);
                if (audio_log_on()) {
                    static int refill_logs = 0;
                    if (refill_logs++ < 4000) {
                        double left = s->active && s->frames ? (double)s->frames - s->pos : 0.0;
                        char sig[64] = "";
                        if (valid_next) chunk_sig(s->bufs[s->cur ^ 1], len, sig);
                        fprintf(stderr, "[Fable/native audio] refill h=%d t=%llums left=%.0f -> data=0x%x len=%u %s%s\n",
                                idx, (unsigned long long)SDL_GetTicks(), left, data, len, sig,
                                valid_next ? "" : (s->active ? " (EMPTY: stream will end)" : " (EMPTY: already ended)"));
                    }
                }
                if (valid_next) {
                    uint64_t nf = len / frame_bytes;
                    if (s->active && s->pos < (double)s->frames && s->frames > 0) {
                        s->next_data = data;
                        s->next_len = len;
                        s->next_frames = nf;
                        s->have_next = 1;
                    } else {
                        s->cur ^= 1;
                        s->data = data;
                        s->len = len;
                        s->frames = nf;
                        s->pos = 0.0;
                        s->active = 1;
                        s->done = 0;
                        s->have_next = 0;
                    }
                    s->refill_requested = 0;
                    s->pending_end = 0;
                } else if (!s->active) {
                    s->done = 1;
                    s->refill_requested = 0;
                    if (s->cb_stop && !s->cb_delivered) s->pending_stop = 1;
                    else s->used = 0;
                } else {
                    /* refill callback had no next chunk; let current chunk end */
                    s->refill_requested = 1;
                }
            }
            pthread_mutex_unlock(&g_lock);
        } else {
            if (snap.cb_stop) call_guest_callback(c, snap.cb_stop, snap.shadow);
            pthread_mutex_lock(&g_lock);
            NativeSample *s = &g_samples[idx];
            if (s->used) { s->active = 0; s->done = 1; s->used = 0; }
            pthread_mutex_unlock(&g_lock);
        }
    }
}

/* ---- SOS DIGI API ---- */

uint32_t ovr_sos9503_sosDIGIDetectInit(Ctx *c) {
    if (c) { g_mem = c->mem; g_memsz = c->memsz; }
    if (audio_log_on()) fprintf(stderr, "[Fable/native audio] DetectInit type=0x%x\n", ARG(0));
    return 0;
}
uint32_t ovr_sos9503_sosDIGIDetectFindFirst(Ctx *c) {
    uint32_t ptr = ARG(0);
    if (c) { g_mem = c->mem; g_memsz = c->memsz; }
    if (audio_log_on()) fprintf(stderr, "[Fable/native audio] DetectFindFirst ptr=0x%x\n", ptr);
    if (ptr && valid_guest(ptr, 0x70)) {
        memset(g_mem + ptr, 0, 0x70);
        /* SOS driver-capability flags checked by Fable at +0x4c (0x25 required),
         * plus minimal wave format fields Fable reads back for InitDriver. */
        st(c, ptr + 0x4c, 0x25, 2);
        st(c, ptr + 0x50, 0x18, 4);
        st(c, ptr + 0x54, 0, 4);
    }
    return 0;
}
uint32_t ovr_sos9503_sosDIGIDetectFindNext(Ctx *c) { (void)c; return 0; }
uint32_t ovr_sos9503_sosDIGIDetectUnInit(Ctx *c) { (void)c; return 0; }
uint32_t ovr_sos9503_sosDIGIInitSystem(Ctx *c) {
    ensure_audio(c);
    return 0;
}
uint32_t ovr_sos9503_sosTIMERInitSystem(Ctx *c) { (void)c; return 0; }
uint32_t ovr_sos9503_sosDIGIInitDriver(Ctx *c) {
    uint32_t out = ARG(1);
    if (audio_log_on()) fprintf(stderr, "[Fable/native audio] InitDriver out=0x%x\n", out);
    if (out && valid_guest(out, 2)) st(c, out, 1, 2);
    ensure_audio(c);
    return 0;
}
uint32_t ovr_sos9503_sosDIGISetActiveWindow(Ctx *c) { (void)c; return 0; }
uint32_t ovr_sos9503_sosDIGIAcquireDriver(Ctx *c) {
    if (audio_log_on()) fprintf(stderr, "[Fable/native audio] AcquireDriver\n");
    ensure_audio(c);
    return 0;
}
uint32_t ovr_sos9503_sosDIGIReleaseDriver(Ctx *c) { (void)c; return 0; }
uint32_t ovr_sos9503_sosDIGIUserService(Ctx *c) {
    process_pending(c);
    return 0;
}

uint32_t ovr_sos9503_sosDIGIStartSample(Ctx *c) {
    process_pending(c);
    ensure_audio(c);
    uint32_t desc = ARG(1), out = ARG(2);
    if (!valid_guest(desc, 0x6c) || !out || !valid_guest(out, 2)) {
        if (audio_log_on()) fprintf(stderr, "[Fable/native audio] StartSample bad args desc=0x%x out=0x%x\n", desc, out);
        return 0x17u;
    }
    uint32_t data = ld(c, desc + 0x00, 4);
    uint32_t len  = ld(c, desc + 0x10, 4);
    uint32_t rate = ld(c, desc + 0x38, 4);
    uint32_t bits = ld(c, desc + 0x3c, 4);
    uint32_t ch   = ld(c, desc + 0x40, 4);
    uint32_t flags = ld(c, desc + 0x44, 4);
    uint32_t vol  = ld(c, desc + 0x30, 4);
    uint32_t pan  = ld(c, desc + 0x48, 4);
    int32_t loops = (int32_t)ld(c, desc + 0x34, 4);
    uint32_t cb_end  = ld(c, desc + 0x60, 4);
    uint32_t cb_stop = ld(c, desc + 0x64, 4);
    if (audio_log_on()) {
        static int start_logs = 0;
        if (cb_end || start_logs++ < 24)
            fprintf(stderr, "[Fable/native audio] StartSample desc=0x%x data=0x%x len=%u rate=%u bits=%u ch=%u flags=0x%x vol=0x%x pan=0x%x loops=%d cb60=0x%x cb64=0x%x\n",
                    desc, data, len, rate, bits, ch, flags, vol, pan, loops, cb_end, cb_stop);
    }
    if (!rate) rate = SAMPLE_MIX_RATE;
    if (!bits) bits = 8;
    if (!ch) ch = 1;
    uint32_t frame_bytes = (bits / 8u) * ch;
    if (!data || !len || !frame_bytes || !valid_guest(data, len)) {
        if (audio_log_on()) fprintf(stderr, "[Fable/native audio] StartSample rejected desc=0x%x data=0x%x len=%u bits=%u ch=%u\n", desc, data, len, bits, ch);
        st(c, out, 0x17u, 2);
        return 0x17u;
    }

    /* Round-robin: the game keeps handles of finished samples and later stops
     * or re-volumes them, so a freed handle must not come straight back. */
    int handle = -1;
    pthread_mutex_lock(&g_lock);
    for (int n = 0; n < SAMPLE_HANDLES; ++n) {
        int h = g_next_handle;
        g_next_handle = h + 1 >= SAMPLE_HANDLES ? 1 : h + 1;
        if (h == 0x17) continue;
        if (!g_samples[h].used) { handle = h; break; }
    }
    if (handle < 0) { pthread_mutex_unlock(&g_lock); st(c, out, 0x17u, 2); return 0x17u; }
    NativeSample *s = &g_samples[handle];
    uint8_t *keep_bufs[2] = { s->bufs[0], s->bufs[1] };
    uint32_t keep_caps[2] = { s->caps[0], s->caps[1] };
    uint32_t shadow = s->shadow;
    memset(s, 0, sizeof *s);
    memcpy(s->bufs, keep_bufs, sizeof keep_bufs);
    memcpy(s->caps, keep_caps, sizeof keep_caps);
    if (!shadow) shadow = win32_guest_alloc(c, SHADOW_SIZE);
    s->shadow = valid_guest(shadow, SHADOW_SIZE) ? shadow : 0;
    if (!s->shadow) { pthread_mutex_unlock(&g_lock); st(c, out, 0x17u, 2); return 0x17u; }
    memset(g_mem + s->shadow, 0, SHADOW_SIZE);
    memcpy(g_mem + s->shadow, g_mem + desc, valid_guest(desc, SHADOW_SIZE) ? SHADOW_SIZE : 0x6c);
    if (!load_chunk_locked(s, 0, data, len)) { pthread_mutex_unlock(&g_lock); st(c, out, 0x17u, 2); return 0x17u; }
    s->used = 1;
    s->active = 1;
    s->handle = (uint32_t)handle;
    s->desc = desc;
    s->data = data;
    s->len = len;
    s->rate = rate;
    s->bits = bits;
    s->channels = ch;
    s->is_unsigned = (flags & 0x8000u) != 0;
    s->loop_count = loops;
    s->vol_l = vol & 0xffffu;
    s->vol_r = (vol >> 16) & 0xffffu;
    if (s->vol_l == 0 && s->vol_r == 0) s->vol_l = s->vol_r = 0x7fffu;
    s->pan = pan;
    s->cb_end = cb_end;
    s->cb_stop = cb_stop;
    s->pos = 0.0;
    s->frames = len / frame_bytes;
    silence_riff_tail(s->bufs[0], len, bits, s->is_unsigned);
    pthread_mutex_unlock(&g_lock);

    if (audio_log_on()) {
        char sig[64];
        chunk_sig(s->bufs[0], len, sig);
        fprintf(stderr, "[Fable/native audio] StartSample -> handle=%d t=%llums %s\n",
                handle, (unsigned long long)SDL_GetTicks(), sig);
    }
    st(c, out, (uint32_t)handle, 2);
    return 0;
}

uint32_t ovr_sos9503_sosDIGIStopSample(Ctx *c) {
    uint32_t handle = ARG(1) & 0xffffu;
    process_pending(c);
    pthread_mutex_lock(&g_lock);
    if (audio_log_on()) {
        static int stop_logs = 0;
        if (stop_logs++ < 16) fprintf(stderr, "[Fable/native audio] StopSample handle=%u\n", handle);
    }
    if (handle > 0 && handle < SAMPLE_HANDLES && g_samples[handle].used) {
        NativeSample *s = &g_samples[handle];
        if (s->active || s->pending_end || s->have_next) {
            s->active = 0;
            s->done = 1;
            s->have_next = 0;
            s->refill_requested = 0;
            s->pending_end = 0;
            if (s->cb_stop && !s->cb_delivered) s->pending_stop = 1;
            else s->used = 0;
        }
    }
    pthread_mutex_unlock(&g_lock);
    process_pending(c);
    return 0;
}

uint32_t ovr_sos9503_sosDIGIStopAllSamples(Ctx *c) {
    pthread_mutex_lock(&g_lock);
    for (int h = 1; h < SAMPLE_HANDLES; ++h) {
        NativeSample *s = &g_samples[h];
        if (!s->used || (!s->active && !s->pending_end && !s->have_next)) continue;
        s->active = 0;
        s->done = 1;
        s->have_next = 0;
        s->refill_requested = 0;
        s->pending_end = 0;
        if (s->cb_stop && !s->cb_delivered) s->pending_stop = 1;
        else s->used = 0;
    }
    pthread_mutex_unlock(&g_lock);
    process_pending(c);
    return 0;
}

uint32_t ovr_sos9503_sosDIGISampleDone(Ctx *c) {
    uint32_t handle = ARG(1) & 0xffffu;
    process_pending(c);
    pthread_mutex_lock(&g_lock);
    int done = 1;
    if (handle > 0 && handle < SAMPLE_HANDLES && g_samples[handle].used) {
        NativeSample *s = &g_samples[handle];
        done = (!s->active || s->done) ? 1 : 0;
    }
    pthread_mutex_unlock(&g_lock);
    return (uint32_t)done;
}

uint32_t ovr_sos9503_sosDIGISetSampleVolume(Ctx *c) {
    uint32_t handle = ARG(1) & 0xffffu;
    uint32_t vol = ARG(2);
    process_pending(c);
    pthread_mutex_lock(&g_lock);
    if (handle > 0 && handle < SAMPLE_HANDLES && g_samples[handle].used) {
        g_samples[handle].vol_l = vol & 0xffffu;
        g_samples[handle].vol_r = (vol >> 16) & 0xffffu;
    }
    pthread_mutex_unlock(&g_lock);
    return 0;
}

uint32_t ovr_sos9503_sosDIGIUnInitDriver(Ctx *c) {
    ovr_sos9503_sosDIGIStopAllSamples(c);
    return 0;
}
uint32_t ovr_sos9503_sosDIGIUnInitSystem(Ctx *c) {
    (void)c;
    if (g_dev) {
        SDL_DestroyAudioStream(g_dev);
        g_dev = NULL;
    }
    pthread_mutex_lock(&g_lock);
    for (int h = 0; h < SAMPLE_HANDLES; ++h) {
        free(g_samples[h].bufs[0]); free(g_samples[h].bufs[1]);
        uint32_t shadow = g_samples[h].shadow;
        memset(&g_samples[h], 0, sizeof g_samples[h]);
        g_samples[h].shadow = shadow; /* guest heap block, reused next init */
    }
    pthread_mutex_unlock(&g_lock);
    return 0;
}
uint32_t ovr_sos9503_sosGetErrorString(Ctx *c) {
    static uint32_t text_va = 0;
    if (!text_va && c) {
        text_va = win32_guest_alloc(c, 64);
        if (text_va && valid_guest(text_va, 64)) {
            const char *msg = "SOS native audio";
            memcpy(g_mem + text_va, msg, strlen(msg) + 1);
        }
    }
    return text_va;
}
