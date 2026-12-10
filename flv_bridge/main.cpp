/*
 * SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026 yi-protect contributors
 *
 * yi_protect_flv_bridge: reads the stock video encoder's shared-memory frame ring
 * (/dev/shm/fshare_frame_buf) and pushes each video/audio stream as UniFi's
 * extendedFlv over TCP, on demand, to the Protect controller's ingest.
 */
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <getopt.h>
#include <strings.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/time.h>

#include <string>

#include "FshareReader.h"
#include "FlvPush.h"
#include "bridge.h"

#include "neaacdec.h"
#include "opus.h"

// Cap for one decoded AAC frame's PCM (AAC-LC 1024 samples/channel, stereo).
#define AAC_MAX_NSAMPS 1024
#define AAC_MAX_NCHANS 2

// Set from -m / RRTSP_MODEL. Kept as the model *name*: all per-model facts are
// looked up in yi-protect/etc/model_table (see modelParams).
static const char *modelName = "";

namespace {

int resolution = RESOLUTION_HIGH;
int audio = 0;     // 0=off, 2=AAC from the ring
int debug = 0;

// ---- Opus track transcode: web/desktop live view decodes only the type-10 Opus
// track (AAC type 8 is recording/mobile); ring AAC -> 48 kHz 20 ms Opus @ 64 kbps.
const int kOpusRate = 48000;
NeAACDecHandle g_aacDec = nullptr;
bool g_aacInit = false;                // NeAACDecInit has parsed the first ADTS header
OpusEncoder *g_opusEnc = nullptr;
int g_aacRate = 16000;                 // actual rate of the ring's AAC
int g_opusFrameSamples = 960;          // 20 ms @ 48 kHz
short g_pcmIn[4096];                   // mono accumulator at g_aacRate
int g_pcmInLen = 0;
double g_rsPos = 0.0;                  // resampler position, in input samples
short g_pcm48[1024];                   // resampled accumulator at 48 kHz
int g_pcm48Len = 0;
// Capture PTS (monotonic ms) of g_pcmIn[0], advanced by sample count so each
// Opus packet gets a smooth 20 ms stamp on the same clock as video/AAC.
double g_pcmInPts = 0.0;
bool g_pcmInPtsValid = false;
double g_pcm48Pts = 0.0;               // PTS of g_pcm48[0]

// The codec's ADC clock is not exactly its declared 16 kHz: the ring delivers
// ~0.3% more samples than the ADTS rate says. Resampling at g_aacRate then
// emits >50 Opus frames/s, and because every packet advances the 20 ms trailer
// grid, the audio clock runs ahead of wall time until ms rejects it for a
// >1000 ms A/V skew a few minutes into a connection. A slow control loop trims
// the resampler so packet production is exactly 50/s of wall time; the pitch
// error is 0.3% and inaudible.
double g_rateScale = 1.0;              // input-rate correction, 1.0 = declared
double g_prodStartMs = 0.0;            // wall ms when the current window opened
unsigned long g_prodPackets = 0;

static double monoMs() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

static double inputRate() {
    return (double)g_aacRate * g_rateScale;
}

// Every 60 s compare the trailer time we emitted (20 ms per packet) with wall
// time and nudge the resampler so the two stay equal. Packets are emitted in
// bursts of 3-4 per 64 ms AAC frame, so a short window is dominated by burst
// noise; a 60 s window resolves the ~0.2% clock error cleanly. One bounded step
// per window settles it; the clamps keep a stall from lurching the pitch.
static void noteOpusPacket() {
    double now = monoMs();
    if (g_prodStartMs <= 0.0) { g_prodStartMs = now; g_prodPackets = 0; }
    g_prodPackets++;
    double elapsed = now - g_prodStartMs;
    if (elapsed < 60000.0) return;
    double emittedMsPerSec = (double)g_prodPackets * 20.0 / elapsed * 1000.0;
    double err = emittedMsPerSec / 1000.0;      // >1: emitted too fast
    if (err > 1.002) err = 1.002;
    if (err < 0.998) err = 0.998;
    g_rateScale *= err;
    if (g_rateScale < 0.98) g_rateScale = 0.98;
    if (g_rateScale > 1.02) g_rateScale = 1.02;
    std::fprintf(stderr,
                 "yi_protect_flv_bridge: opus clock %.1f ms/s; resample scale %.4f\n",
                 emittedMsPerSec, g_rateScale);
    g_prodStartMs = now;
    g_prodPackets = 0;
}

void emitOpusPacket(const unsigned char *data, size_t len, double ptsMs) {
    output_frame of;
    of.frame.assign(data, data + len);
    of.time = (uint32_t)(int64_t)(ptsMs + 0.5);
    if (flvPushActive(FLV_CH_HIGH)) flvPushEnqueueOpus(FLV_CH_HIGH, of);
    if (flvPushActive(FLV_CH_LOW)) flvPushEnqueueOpus(FLV_CH_LOW, of);
    if (flvPushActive(FLV_CH_MED)) flvPushEnqueueOpus(FLV_CH_MED, of);
}

// Linear-upsample g_pcmIn to 48 kHz and emit 20 ms Opus frames; the mic band is
// <= 8 kHz, so interpolation images land above it.
void flushOpusFrames() {
    const double inRate = inputRate();
    const double step = inRate / (double)kOpusRate;
    unsigned char opusBuf[1500];
    while ((int)g_rsPos + 1 < g_pcmInLen) {
        int idx = (int)g_rsPos;
        double f = g_rsPos - idx;
        double v = g_pcmIn[idx] * (1.0 - f) + g_pcmIn[idx + 1] * f;
        if (g_pcm48Len == 0)
            g_pcm48Pts = g_pcmInPts + g_rsPos * 1000.0 / inRate;
        g_pcm48[g_pcm48Len++] = (short)(v >= 0.0 ? v + 0.5 : v - 0.5);
        if (g_pcm48Len >= g_opusFrameSamples) {
            int n = opus_encode(g_opusEnc, g_pcm48, g_opusFrameSamples, opusBuf, sizeof(opusBuf));
            if (n > 0) { emitOpusPacket(opusBuf, (size_t)n, g_pcm48Pts); noteOpusPacket(); }
            g_pcm48Len = 0;
        }
        g_rsPos += step;
    }
    // Drop input samples we've fully consumed, always keeping the one that
    // straddles the current fractional position (index 0 after the shift).
    int consumed = (int)g_rsPos;
    if (consumed > g_pcmInLen - 1) consumed = g_pcmInLen - 1;
    if (consumed < 0) consumed = 0;
    if (consumed > 0) {
        memmove(g_pcmIn, g_pcmIn + consumed,
                (size_t)(g_pcmInLen - consumed) * sizeof(short));
        g_pcmInLen -= consumed;
        g_rsPos -= consumed;
        g_pcmInPts += consumed * 1000.0 / inRate;
    }
}

void transcodeAacToOpus(std::vector<unsigned char> &adts, uint32_t ptsMs) {
    if (!g_aacDec) return;
    // ADTS: NeAACDecInit() consumes the first header, so frame 1 decodes from
    // the remainder; later frames go in whole (FAAD2 skips their headers).
    const unsigned char *in = adts.data();
    size_t inLen = adts.size();
    if (!g_aacInit) {
        unsigned long sr = 0;
        unsigned char ch = 0;
        int used = NeAACDecInit(g_aacDec, const_cast<unsigned char *>(in), inLen, &sr, &ch);
        if (used < 0) return;  // header not complete yet; retry next frame
        g_aacInit = true;
        in += used;
        inLen -= (size_t)used;
    }
    if (inLen == 0) return;
    NeAACDecFrameInfo info;
    short *pcm = (short *)NeAACDecDecode(g_aacDec, &info,
                                         const_cast<unsigned char *>(in), inLen);
    if (pcm == nullptr || info.error > 0) return;

    // Create the encoder lazily, once, from the stream's actual rate.
    if (!g_opusEnc) {
        int rate = (int)info.samplerate;
        if (rate != 8000 && rate != 12000 && rate != 16000 && rate != 24000 &&
            rate != 48000) {
            rate = 16000;
        }
        g_aacRate = rate;
        int err = OPUS_OK;
        g_opusEnc = opus_encoder_create(kOpusRate, 1, OPUS_APPLICATION_AUDIO, &err);
        if (err != OPUS_OK || g_opusEnc == nullptr) {
            std::fprintf(stderr, "yi_protect_flv_bridge: opus_encoder_create(%d) failed: %s\n",
                         kOpusRate, opus_strerror(err));
            g_opusEnc = nullptr;
            return;
        }
        opus_encoder_ctl(g_opusEnc, OPUS_SET_BITRATE(64000));
    }

    int nch = info.channels > 0 ? info.channels : 1;
    int nsamp = (int)(info.samples / (unsigned int)nch);
    const int cap = (int)(sizeof(g_pcmIn) / sizeof(g_pcmIn[0]));
    if (nsamp > AAC_MAX_NSAMPS * AAC_MAX_NCHANS) nsamp = AAC_MAX_NSAMPS * AAC_MAX_NCHANS;
    // Muted: still decode so the encoder learns the real rate, but hand it
    // silence; FlvPush substitutes silent AAC on the type-8 track too.
    if (flvPushAudioMuted()) {
        memset(pcm, 0, sizeof(short) * (size_t)nsamp * (size_t)nch);
    }
    // This frame's first sample lands at g_pcmInLen. Keep the sample-count
    // clock unless the frame's PTS disagrees by >100 ms (a dropout).
    const double inRate = inputRate();
    double expect = g_pcmInPts + g_pcmInLen * 1000.0 / inRate;
    int32_t off = (int32_t)(ptsMs - (uint32_t)(int64_t)expect);   // wrap-safe
    if (!g_pcmInPtsValid || off > 100 || off < -100) {
        g_pcmInPts = (double)ptsMs - g_pcmInLen * 1000.0 / inRate;
        g_pcmInPtsValid = true;
    }
    // info.samples counts all channels; a stereo block is interleaved, so take
    // the left channel (the ring's mic is mono in practice anyway).
    if (nch == 1) {
        for (int i = 0; i < nsamp && g_pcmInLen < cap; i++) g_pcmIn[g_pcmInLen++] = pcm[i];
    } else {
        for (int i = 0; i < nsamp && g_pcmInLen < cap; i++) g_pcmIn[g_pcmInLen++] = pcm[i * nch];
    }
    flushOpusFrames();
}

struct EmitCtx {
    int resolution;
    int audio;
};

bool emitFrame(void *vctx, int frameType, std::vector<unsigned char> &&payload,
               uint32_t time, uint16_t streamCounter) {
    EmitCtx *ctx = (EmitCtx *)vctx;

    // A streamCounter gap means lost frames: restart the channel on a keyframe.
    // Trusted only after 100 consecutive +1 steps prove it is per-stream.
    if (frameType == TYPE_HIGH || frameType == TYPE_LOW) {
        static bool seen[2], trusted[2];
        static uint16_t last[2];
        static unsigned run[2];
        static unsigned long gaps[2];
        int s = frameType == TYPE_HIGH ? 0 : 1;
        bool step = streamCounter == (uint16_t)(last[s] + 1);
        if (seen[s] && step && !trusted[s] && ++run[s] >= 100) trusted[s] = true;
        if (seen[s] && !step && !trusted[s]) run[s] = 0;
        if (seen[s] && !step && trusted[s]) {
            unsigned long n = ++gaps[s];
            if ((n & (n - 1)) == 0)
                fprintf(stderr, "fshare: %s stream gap %u -> %u (%lu gaps total)\n",
                        s == 0 ? "HIGH" : "LOW", last[s], streamCounter, gaps[s]);
            if (s == 0) {
                flvPushDiscontinuity(FLV_CH_HIGH);
            } else {
                flvPushDiscontinuity(FLV_CH_LOW);
                flvPushDiscontinuity(FLV_CH_MED);
            }
        }
        seen[s] = true;
        last[s] = streamCounter;
    }

    // YIP_TEE=<prefix>: HIGH bytes -> <prefix>.h264, per-frame
    // "wall_ms counter bytes offset" -> <prefix>.idx; stops at 300 MB.
    if (frameType == TYPE_HIGH) {
        static FILE *teeData, *teeIdx;
        static bool teeInit;
        static unsigned long long teeOff;
        if (!teeInit) {
            teeInit = true;
            const char *p = getenv("YIP_TEE");
            if (p && *p) {
                std::string base(p);
                teeData = fopen((base + ".h264").c_str(), "wb");
                teeIdx = fopen((base + ".idx").c_str(), "w");
            }
        }
        if (teeData && teeIdx && teeOff < 300ull * 1024 * 1024) {
            struct timeval tv;
            gettimeofday(&tv, nullptr);
            fwrite(payload.data(), 1, payload.size(), teeData);
            fprintf(teeIdx, "%lld %u %zu %llu\n",
                    (long long)tv.tv_sec * 1000 + tv.tv_usec / 1000,
                    streamCounter, payload.size(), teeOff);
            teeOff += payload.size();
            fflush(teeData);
            fflush(teeIdx);
        }
    }

    output_frame of;
    of.frame = std::move(payload);
    of.time = time;

    if (frameType == TYPE_HIGH) {
        if (ctx->resolution == RESOLUTION_HIGH || ctx->resolution == RESOLUTION_BOTH) {
            if (flvPushActive(FLV_CH_HIGH)) flvPushEnqueue(FLV_CH_HIGH, of);
        }
    } else if (frameType == TYPE_LOW) {
        // The app's LQ/Auto view requests video3; it must carry the real LOW
        // frames or LQ shows the HIGH feed. HQ uses video1.
        if (ctx->resolution != RESOLUTION_HIGH) {
            if (flvPushActive(FLV_CH_LOW)) flvPushEnqueue(FLV_CH_LOW, of);
            if (flvPushActive(FLV_CH_MED)) flvPushEnqueue(FLV_CH_MED, of);
        }
    } else if (frameType == TYPE_AAC) {
        if (ctx->audio == 2) {
            if (flvPushActive(FLV_CH_HIGH)) flvPushEnqueueAudio(FLV_CH_HIGH, of);
            if (flvPushActive(FLV_CH_LOW)) flvPushEnqueueAudio(FLV_CH_LOW, of);
            if (flvPushActive(FLV_CH_MED)) flvPushEnqueueAudio(FLV_CH_MED, of);
            transcodeAacToOpus(of.frame, of.time);
        }
    }
    return true;
}

void printUsage(const char *prog) {
    std::fprintf(stderr,
                 "\nUsage: %s [options]\n\n"
                 "\t-m MODEL   camera model (y623, h52ga, r35gb, ...)\n"
                 "\t-r RES     resolution: low, high, both or none (default high)\n"
                 "\t-a AUDIO   audio: no, aac (aac = read AAC from the ring)\n"
                 "\t-d DEBUG   debug bitmask (0 none)\n"
                 "\t-h         print this help\n",
                 prog);
}

}  // namespace

int main(int argc, char **argv) {
    // Defaults mirrored from the legacy daemon's CLI.
    while (true) {
        static struct option longOptions[] = {
            {"model", required_argument, nullptr, 'm'},
            {"resolution", required_argument, nullptr, 'r'},
            {"audio", required_argument, nullptr, 'a'},
            {"debug", required_argument, nullptr, 'd'},
            {"help", no_argument, nullptr, 'h'},
            {nullptr, 0, nullptr, 0},
        };
        int c = getopt_long(argc, argv, "m:r:a:d:h", longOptions, nullptr);
        if (c == -1) break;

        switch (c) {
        case 'm': modelName = optarg; break;
        case 'r':
            if (strcasecmp("low", optarg) == 0) resolution = RESOLUTION_LOW;
            else if (strcasecmp("high", optarg) == 0) resolution = RESOLUTION_HIGH;
            else if (strcasecmp("both", optarg) == 0) resolution = RESOLUTION_BOTH;
            else if (strcasecmp("none", optarg) == 0) resolution = RESOLUTION_NONE;
            break;
        case 'a':
            if (strcasecmp("no", optarg) == 0) audio = 0;
            else if (strcasecmp("aac", optarg) == 0) audio = 2;
            break;
        case 'd': debug = (int)strtol(optarg, nullptr, 10); break;
        case 'h':
            printUsage(argv[0]);
            return 0;
        default:
            printUsage(argv[0]);
            return 1;
        }
    }

    // Environment overrides, for parity with the legacy daemon.
    const char *env = getenv("RRTSP_MODEL");
    if (env != nullptr) modelName = env;
    env = getenv("RRTSP_RES");
    if (env != nullptr) {
        if (strcasecmp("low", env) == 0) resolution = RESOLUTION_LOW;
        else if (strcasecmp("high", env) == 0) resolution = RESOLUTION_HIGH;
        else if (strcasecmp("both", env) == 0) resolution = RESOLUTION_BOTH;
        else if (strcasecmp("none", env) == 0) resolution = RESOLUTION_NONE;
    }
    env = getenv("RRTSP_AUDIO");
    if (env != nullptr) {
        if (strcasecmp("no", env) == 0) audio = 0;
        else if (strcasecmp("aac", env) == 0) audio = 2;
    }
    env = getenv("RRTSP_DEBUG");
    if (env != nullptr) debug = (int)strtol(env, nullptr, 10);

    struct stat st;
    if (stat(FSHARE_BUF_FILE, &st) != 0 || st.st_size <= 0) {
        std::fprintf(stderr, "yi_protect_flv_bridge: cannot size %s (is rmm running?)\n",
                     FSHARE_BUF_FILE);
        return 1;
    }

    ModelParams mp = modelParams(modelName);
    // Run slightly above the stock encoder's own priority so a busy box still
    // drains the ring in time.
    setpriority(PRIO_PROCESS, 0, -10);
    std::fprintf(stderr, "yi_protect_flv_bridge: model=%s resolution=%d audio=%d "
                         "ring=%lld offset=%u header=%d high=%ux%u bitrate=%u ptz=%d\n",
                 modelName, resolution, audio, (long long)st.st_size,
                 mp.offset, mp.headerSize, mp.highWidth, mp.highHeight,
                 mp.highBitrate, mp.ptz ? 1 : 0);

    // Per-model HIGH geometry/bitrate reach FlvPush as data, not a model branch.
    flvPushSetHighResolution(mp.highWidth, mp.highHeight);
    flvPushSetHighBandwidth(mp.highBitrate);

    // Starts the control-FIFO thread and per-channel state.
    flvPushInit();

    // AAC decoder for the AAC->Opus transcode (Opus encoder is created
    // lazily on the first decoded frame, once the real sample rate is known).
    if (audio == 2) {
        g_aacDec = NeAACDecOpen();
        if (g_aacDec) {
            NeAACDecConfigurationPtr cfg = NeAACDecGetCurrentConfiguration(g_aacDec);
            cfg->defObjectType = LC;
            cfg->defSampleRate = 16000;      // ring's AAC rate (ADTS confirms it)
            cfg->outputFormat = FAAD_FMT_16BIT;
            cfg->dontUpSampleImplicitSBR = 1;  // keep the stream's real rate
            NeAACDecSetConfiguration(g_aacDec, cfg);
        } else {
            std::fprintf(stderr, "yi_protect_flv_bridge: NeAACDecOpen failed; Opus track disabled\n");
        }
    }
    flvPushSetOpusEnabled(audio == 2 && g_aacDec != nullptr);

    EmitCtx ctx{resolution, audio};
    FshareReader reader(debug);
    FshareReader::Config cfg;
    cfg.size = (size_t)st.st_size;
    cfg.offset = mp.offset;
    cfg.headerSize = mp.headerSize;
    reader.run(cfg, emitFrame, &ctx);

    return 0;
}
