// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 yi-protect contributors

// FlvPush implementation. See FlvPush.h.
#include "FlvPush.h"
#include "flvbytes.h"
#include "hevc_flv.h"
#include "keyframe.h"
#include "tsutil.h"

#include <cstdio>
#include <cstring>
#include <strings.h>
#include <cstdint>
#include <cstdlib>
#include <vector>
#include <string>
#include <pthread.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <netdb.h>
#include <errno.h>
#include <csignal>
#include <sys/time.h>
#include <time.h>

// Per-model HIGH-channel geometry, set by main() from the model table before
// flvPushInit(). FlvPush never sees the model name.
static unsigned g_highWidth = 2304;
static unsigned g_highHeight = 1296;
// Per-model HIGH-channel declared bitrate (bps), likewise set by main(). Must
// match the Go client's video1 declaration (see main.go handleVideoSettings).
static unsigned g_highBandwidth = 2000000;

// Monotonic: stream time must not jump when avclient's timeSync steps the
// wall clock. Only epochMillis() (onClockSync's wallClock) is wall time.
static double nowSeconds() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static double epochMillis() {
    struct timeval tv;
    gettimeofday(&tv, nullptr);
    return (double)tv.tv_sec * 1000.0 + (double)tv.tv_usec / 1000.0;
}

namespace {

// onMetaData fields: width/height/fps match the real encoder output;
// channelId/streamId/videoBandwidth match the Go client's handleVideoSettings().
struct ChannelState {
    output_queue flvQueue;
    // AAC queue (one mic feeds every channel). cachedAsc comes from the first
    // ADTS header and is reused across reconnects (rate/channels never change).
    output_queue audioQueue;
    // Opus queue (FLV tag type 10, 48 kHz): the controller's web-live path plays
    // only Opus; AAC (type 8, 16 kHz) serves recording and mobile.
    output_queue opusQueue;
    unsigned char cachedAsc[2];
    bool haveCachedAsc;
    pthread_mutex_t stateMutex;
    volatile int activeFd;
    volatile unsigned generation;
    std::string streamName;

    // Dial target + desired state for redialling a vanished peer: the Go client
    // does not resend CONNECT for an unchanged destination.
    std::string host;
    int port;
    bool wantConnected;

    // SPS/PPS (and VPS for HEVC) cached across reconnects (stateMutex): the
    // ingest drops the connection unless the sequence header ships with onMetaData.
    std::vector<unsigned char> cachedSps, cachedPps, cachedVps;
    bool haveCachedSpsPps;

    double channelId, streamId, videoBandwidth, videoFps, videoWidth, videoHeight;

    // Measured fps, cached across reconnects; 0 = not yet measured (use videoFps).
    double cachedMeasuredFps;

    // After an overflow (flvQueue.mutex), non-key frames are refused until the
    // next IDR, so the viewer freezes instead of smearing.
    bool dropUntilKey = false;
    unsigned long droppedFrames = 0;
};

ChannelState g_ch[FLV_CH_COUNT];
bool g_initDone = false;

bool nalIsSps(unsigned char hdr) { return (hdr & 0x1f) == 7; }
bool nalIsPps(unsigned char hdr) { return (hdr & 0x1f) == 8; }
bool nalIsIdr(unsigned char hdr) { return (hdr & 0x1f) == 5; }

// Per-channel video codec (default H.264), set by the Go client's "CODEC" FIFO
// command so the muxer emits the matching FLV tags (codec 7 vs 12).
static int g_channelCodec[FLV_CH_COUNT] = { FLV_CODEC_H264, FLV_CODEC_H264, FLV_CODEC_H264 };
static pthread_mutex_t g_codecMutex = PTHREAD_MUTEX_INITIALIZER;

static int channelCodec(int channel) {
    int c;
    pthread_mutex_lock(&g_codecMutex);
    c = (channel >= 0 && channel < FLV_CH_COUNT) ? g_channelCodec[channel] : FLV_CODEC_H264;
    pthread_mutex_unlock(&g_codecMutex);
    return c;
}

// -------- byte buffer / socket write helpers --------

// Dumps raw bytes to a fixed per-channel file, for diagnosing on-wire issues.
const char *dumpPathFor(int channel, bool sync) {
    if (sync) {
        if (channel == FLV_CH_HIGH) return "/tmp/flvpush_sync_high.bin";
        if (channel == FLV_CH_MED) return "/tmp/flvpush_sync_medium.bin";
        return "/tmp/flvpush_sync_low.bin";
    }
    if (channel == FLV_CH_HIGH) return "/tmp/flvpush_dump_high.bin";
    if (channel == FLV_CH_MED) return "/tmp/flvpush_dump_medium.bin";
    return "/tmp/flvpush_dump_low.bin";
}

void hexDump(int channel, const char *label, const unsigned char *data, size_t len, const char *pathOverride = nullptr) {
    static const bool enabled = getenv("FLVPUSH_DUMP_RAW") != nullptr;
    if (!enabled) return;
    const char *path = pathOverride ? pathOverride : dumpPathFor(channel, false);
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return;
    write(fd, data, len);
    close(fd);
    fprintf(stderr, "FlvPush[%d]: %s: wrote %zu raw bytes to %s\n", channel, label, len, path);
}

// Drains inbound bytes and reports whether the peer is still there; without a
// recv() an abandoned connection stays ESTABLISHED and we push into a void.
static bool peerStillAlive(int fd) {
    unsigned char buf[512];
    for (;;) {
        ssize_t n = recv(fd, buf, sizeof(buf), MSG_DONTWAIT);
        if (n > 0) continue; // drain and keep checking, there may be more
        if (n == 0) return false; // orderly close
        if (errno == EAGAIN || errno == EWOULDBLOCK) return true; // nothing pending, still alive
        if (errno == EINTR) continue;
        return false; // any other error: treat as dead
    }
}

bool writeAll(int fd, const unsigned char *data, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, data + off, len - off);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            return false;
        }
        off += (size_t)n;
    }
    return true;
}

// AMF0 string (0x02 + u16 length + bytes), for the top-level tag name.
void amf0_string_typed(std::vector<unsigned char> &b, const std::string &s) {
    put_u8(b, 0x02);
    put_u16(b, (uint16_t)s.size());
    put_bytes(b, (const unsigned char *)s.data(), s.size());
}
// AMF0 object property NAME: bare u16-length string, no type prefix (property
// VALUES are still fully typed).
void amf0_prop_name(std::vector<unsigned char> &b, const std::string &s) {
    put_u16(b, (uint16_t)s.size());
    put_bytes(b, (const unsigned char *)s.data(), s.size());
}
void amf0_prop_string(std::vector<unsigned char> &b, const std::string &name, const std::string &val) {
    amf0_prop_name(b, name);
    amf0_string_typed(b, val);
}
void amf0_prop_number(std::vector<unsigned char> &b, const std::string &name, double val) {
    amf0_prop_name(b, name);
    put_u8(b, 0x00); // AMF0 number
    unsigned char buf[8];
    memcpy(buf, &val, 8);
    // Big-endian IEEE754 on wire; host is little-endian ARM.
    for (int i = 0; i < 8; i++) b.push_back(buf[7 - i]);
}
void amf0_prop_bool(std::vector<unsigned char> &b, const std::string &name, bool val) {
    amf0_prop_name(b, name);
    put_u8(b, 0x01); // AMF0 boolean
    put_u8(b, val ? 1 : 0);
}
// Property whose value is a nested AMF0 object; caller ends it with
// amf0_object_end().
void amf0_prop_object_begin(std::vector<unsigned char> &b, const std::string &name) {
    amf0_prop_name(b, name);
    put_u8(b, 0x03); // AMF0 Object marker
}
void amf0_object_end(std::vector<unsigned char> &b) {
    put_u16(b, 0); put_u8(b, 0x09); // empty name + object-end marker
}

// Writes a complete FLV tag (11-byte header + data + PreviousTagSize) to buf.
void writeFlvTag(std::vector<unsigned char> &buf, uint8_t tagType,
                  const std::vector<unsigned char> &data, uint32_t timestampMs) {
    uint32_t dataSize = (uint32_t)data.size();
    put_u8(buf, tagType);
    put_u24(buf, dataSize);
    put_u24(buf, timestampMs & 0xffffff);
    put_u8(buf, (timestampMs >> 24) & 0xff); // timestamp extended
    put_u24(buf, 0); // stream id, always 0
    put_bytes(buf, data.data(), data.size());
    put_u32(buf, 11 + dataSize);
}

// extendedFlv trailer after every tag: 0x00, 3-byte clock marker, 4 zero bytes,
// 64-bit BE elapsed time in the marker's own ticks (docs/flv-bridge.md).
void writeTimestampTrailerClock(std::vector<unsigned char> &buf, uint32_t marker,
                                double clock, double elapsedSeconds) {
    put_u8(buf, 0);
    put_u24(buf, marker);
    put_u32(buf, 0);
    uint64_t ticks = (uint64_t)(elapsedSeconds * clock);
    put_u32(buf, (uint32_t)(ticks >> 32));
    put_u32(buf, (uint32_t)ticks);
}

// Video/metadata (90000) or legacy non-video (11025) marker.
void writeTimestampTrailer(std::vector<unsigned char> &buf, bool isPacket, double elapsedSeconds) {
    if (isPacket)
        writeTimestampTrailerClock(buf, 0x015F90, 90000.0, elapsedSeconds);
    else
        writeTimestampTrailerClock(buf, 0x002B11, 11025.0, elapsedSeconds);
}

// onMetaData as a real camera sends it: AMF0 object (not ECMA array), no codec
// ids, audio* always present, alphabetical order (docs/flv-bridge.md).
std::vector<unsigned char> buildOnMetaData(const std::string &streamName,
                                            double channelId, double streamId,
                                            double videoBandwidth, double videoFps,
                                            double videoWidth, double videoHeight,
                                            bool hasAudio, double audioChannels,
                                            double audioFrequency) {
    std::vector<unsigned char> body;
    amf0_string_typed(body, "onMetaData");
    put_u8(body, 0x03); // AMF0 Object marker
    // Real G3 declares its AAC bitrate (64000); a hardcoded 0 logged our audio
    // as "0 b/s" and left the web-live Opus transcode with no audio track.
    amf0_prop_number(body, "audioBandwidth", 64000);
    amf0_prop_number(body, "audioChannels", audioChannels);
    amf0_prop_number(body, "audioFrequency", audioFrequency);
    amf0_prop_number(body, "channelId", channelId);
    // Real cameras declare true; with our tags true fails ("Unexpected clockrate value").
    amf0_prop_bool(body, "extendedFormat", false);
    // True once an ASC is cached for this channel (see call site).
    amf0_prop_bool(body, "hasAudio", hasAudio);
    amf0_prop_bool(body, "hasVideo", true);
    amf0_prop_number(body, "streamId", streamId);
    amf0_prop_string(body, "streamName", streamName);
    amf0_prop_number(body, "videoBandwidth", videoBandwidth);
    amf0_prop_number(body, "videoFps", videoFps);
    amf0_prop_number(body, "videoHeight", videoHeight);
    amf0_prop_number(body, "videoWidth", videoWidth);
    put_u16(body, 0); put_u8(body, 0x09); // end marker (empty name + object-end)
    return body;
}

// onClockSync/onMpma (UniFi extension) are required: without onClockSync the
// controller drops every chunk ("no last known clock sync"). Sent before each IDR.
std::vector<unsigned char> buildOnClockSync(double streamClockMs, double wallClockMs) {
    std::vector<unsigned char> body;
    amf0_string_typed(body, "onClockSync");
    put_u8(body, 0x03); // AMF0 Object marker
    amf0_prop_number(body, "streamClock", streamClockMs);
    amf0_prop_number(body, "streamClockBase", 0);
    amf0_prop_number(body, "wallClock", wallClockMs);
    amf0_object_end(body);
    return body;
}

std::vector<unsigned char> buildOnMpma() {
    std::vector<unsigned char> body;
    amf0_string_typed(body, "onMpma");
    put_u8(body, 0x03); // AMF0 Object marker
    // Encoder bitrate bounds for the controller's adaptive-bitrate logic;
    // exact values need not match our encoder, only the tag shape.
    amf0_prop_object_begin(body, "cs");
    amf0_prop_number(body, "cur", 1500000);
    amf0_prop_number(body, "max", 1500000);
    amf0_prop_number(body, "min", 1500000);
    amf0_object_end(body);
    amf0_prop_object_begin(body, "m");
    amf0_prop_number(body, "cur", 750000);
    amf0_prop_number(body, "max", 1500000);
    amf0_prop_number(body, "min", 750000);
    amf0_object_end(body);
    amf0_prop_number(body, "r", 0);
    amf0_prop_object_begin(body, "sp");
    amf0_prop_number(body, "cur", 1500000);
    amf0_prop_number(body, "max", 1500000);
    amf0_prop_number(body, "min", 150000);
    amf0_object_end(body);
    amf0_prop_number(body, "t", 750000);
    amf0_object_end(body);
    return body;
}

// AVCDecoderConfigurationRecord (AVCPacketType=0), built from real SPS/PPS.
std::vector<unsigned char> buildAvcSequenceHeader(const std::vector<unsigned char> &sps,
                                                   const std::vector<unsigned char> &pps) {
    std::vector<unsigned char> tag;
    put_u8(tag, 0x17); // frametype=1 (key), codecid=7 (AVC)
    put_u8(tag, 0x00); // AVCPacketType=0 (seq header)
    put_u24(tag, 0);   // composition time = 0

    std::vector<unsigned char> rec;
    put_u8(rec, 0x01); // configurationVersion
    put_u8(rec, sps.size() > 1 ? sps[1] : 0x64); // profile_idc
    put_u8(rec, sps.size() > 2 ? sps[2] : 0x00); // profile_compat
    put_u8(rec, sps.size() > 3 ? sps[3] : 0x1f); // level_idc
    put_u8(rec, 0xff); // 6 bits reserved(111111) + lengthSizeMinusOne=3 (4-byte lengths)
    put_u8(rec, 0xe1); // 3 bits reserved(111) + numOfSPS=1
    put_u16(rec, (uint16_t)sps.size());
    put_bytes(rec, sps.data(), sps.size());
    put_u8(rec, 0x01); // numOfPPS
    put_u16(rec, (uint16_t)pps.size());
    put_bytes(rec, pps.data(), pps.size());

    put_bytes(tag, rec.data(), rec.size());
    return tag;
}

std::vector<unsigned char> buildNaluTag(const unsigned char *nal, size_t len, bool isKey) {
    std::vector<unsigned char> tag;
    put_u8(tag, isKey ? 0x17 : 0x27); // frametype (1=key,2=inter), codecid=7
    put_u8(tag, 0x01); // AVCPacketType=1 (NALU)
    put_u24(tag, 0);   // composition time
    put_u32(tag, (uint32_t)len); // AVCC 4-byte length prefix
    put_bytes(tag, nal, len);
    return tag;
}

// -------- Audio: 7-byte ADTS header (no CRC) + raw AAC -> FLV tags --------
// Rate/channels come from each ADTS header; object type is fixed AAC LC.

static bool adtsSyncWordOk(const unsigned char *d, size_t len) {
    return len >= 7 && d[0] == 0xFF && (d[1] & 0xF0) == 0xF0;
}

static const unsigned kAdtsSampleRateTable[16] = {
    96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050,
    16000, 12000, 11025, 8000, 7350, 0, 0, 0
};

// sampling_frequency_index and channel_configuration from ADTS bytes 2-3.
static void parseAdtsHeader(const unsigned char *d, uint8_t *samplingFreqIdx, uint8_t *channelConfig) {
    *samplingFreqIdx = (d[2] >> 2) & 0x0F;
    *channelConfig = ((d[2] & 0x01) << 2) | ((d[3] >> 6) & 0x03);
}

static void buildAudioSpecificConfig(uint8_t samplingFreqIdx, uint8_t channelConfig, unsigned char asc[2]) {
    const uint8_t audioObjectType = 2; // AAC LC
    asc[0] = (audioObjectType << 3) | (samplingFreqIdx >> 1);
    asc[1] = (samplingFreqIdx << 7) | (channelConfig << 3);
}

// Silent raw AAC-LC mono frame (1024 samples, any rate), sent while muted so the
// track keeps flowing like real hardware. From ffmpeg anullsrc->aac (steady state).
static const unsigned char kSilentAacMono[] = {0x01, 0x18, 0x20, 0x07};

std::vector<unsigned char> buildAacSequenceHeaderTag(const unsigned char asc[2]) {
    std::vector<unsigned char> tag;
    put_u8(tag, 0xAF); // SoundFormat=10(AAC), SoundRate=3, SoundSize=1, SoundType=1 (fixed, spec convention)
    put_u8(tag, 0x00); // AACPacketType=0 (sequence header)
    put_bytes(tag, asc, 2);
    return tag;
}

std::vector<unsigned char> buildAacRawTag(const unsigned char *aac, size_t len) {
    std::vector<unsigned char> tag;
    tag.reserve(len + 2);
    put_u8(tag, 0xAF);
    put_u8(tag, 0x01); // AACPacketType=1 (raw AAC frame)
    put_bytes(tag, aac, len);
    return tag;
}

// Splits an Annex-B buffer (possibly several start-code delimited NALs) into
// NAL [begin, end) spans, start codes excluded.
void splitAnnexB(const std::vector<unsigned char> &buf, std::vector<std::pair<size_t, size_t>> &spans) {
    size_t n = buf.size();
    // scStart = index of the "00 00 01" (or "00 00 00 01"), nalStart = index
    // of the first byte of NAL data (right after that start code).
    std::vector<std::pair<size_t, size_t>> markers; // (scStart, nalStart)
    size_t i = 0;
    while (i + 3 <= n) {
        if (buf[i] == 0 && buf[i + 1] == 0 && buf[i + 2] == 1) {
            markers.push_back(std::make_pair(i, i + 3));
            i += 3;
            continue;
        }
        if (i + 4 <= n && buf[i] == 0 && buf[i + 1] == 0 && buf[i + 2] == 0 && buf[i + 3] == 1) {
            markers.push_back(std::make_pair(i, i + 4));
            i += 4;
            continue;
        }
        i++;
    }
    for (size_t k = 0; k < markers.size(); k++) {
        size_t begin = markers[k].second;
        size_t end = (k + 1 < markers.size()) ? markers[k + 1].first : n;
        if (end > begin) spans.push_back(std::make_pair(begin, end));
    }
}

struct PushThreadArg {
    int channel;
    unsigned generation;
};

} // namespace

bool flvPushActive(int channel) {
    if (channel < 0 || channel >= FLV_CH_COUNT) return false;
    return g_ch[channel].activeFd >= 0;
}

// Mic mute state, set by the control FIFO's `MUTE on|off` when the
// controller's ChangeVideoSettings audio.volume hits 0 (see FlvPush.h).
static volatile int g_audioMuted = 0;

bool flvPushAudioMuted() { return g_audioMuted != 0; }

// mediad's capture/encode rate (SRC_FPS); declared until measureFps() has data.
static const double kEncoderFps = 20;
static const double kLowFps = 15;   /* native substream rate */

// Real fps from frame arrival intervals over a rolling window; runs for every
// encoder frame, viewers or not.
static void measureFps(ChannelState &c, int channel) {
    static double lastFrameWallSec[FLV_CH_COUNT] = {0};
    static double intervalSum[FLV_CH_COUNT] = {0};
    static int intervalCount[FLV_CH_COUNT] = {0};
    const int kWindowFrames = 30; // recompute roughly twice a second at 15fps, once a second at 30fps

    double now = nowSeconds();
    double last = lastFrameWallSec[channel];
    lastFrameWallSec[channel] = now;
    if (last <= 0) return; // first frame ever seen on this channel: no interval yet

    double dt = now - last;
    if (dt <= 0 || dt > 1.0) return; // guard against clock weirdness or a real gap (reconnect, stall)

    intervalSum[channel] += dt;
    intervalCount[channel]++;
    if (intervalCount[channel] >= kWindowFrames) {
        double avgIntervalSec = intervalSum[channel] / intervalCount[channel];
        double measuredFps = avgIntervalSec > 0 ? (1.0 / avgIntervalSec) : 0;
        intervalSum[channel] = 0;
        intervalCount[channel] = 0;
        if (measuredFps > 1.0 && measuredFps < 120.0) { // sanity bounds, reject garbage
            pthread_mutex_lock(&c.stateMutex);
            double prev = c.cachedMeasuredFps;
            c.cachedMeasuredFps = measuredFps;
            pthread_mutex_unlock(&c.stateMutex);
            if (prev <= 0 || (measuredFps > prev * 1.2 || measuredFps < prev * 0.8)) {
                fprintf(stderr, "FlvPush[%d]: measured fps=%.2f (was declaring hardcoded/previous=%.2f)\n",
                        channel, measuredFps, prev);
            }
        }
    }
}

void flvPushEnqueue(int channel, const output_frame &f) {
    if (channel < 0 || channel >= FLV_CH_COUNT) return;
    if (!flvPushActive(channel)) return;
    ChannelState &c = g_ch[channel];
    measureFps(c, channel);
    bool key = annexBFrameIsKey(f.frame, channelCodec(channel) == FLV_CODEC_H265);
    unsigned long dropped = 0;
    pthread_mutex_lock(&c.flvQueue.mutex);
    if (c.dropUntilKey && !key) {
        c.droppedFrames++;
    } else {
        c.dropUntilKey = false;
        if (c.flvQueue.frame_queue.size() >= MAX_QUEUE_SIZE) {
            // Dropping single frames leaves later P frames referencing a lost
            // one; flush the whole backlog and resume on a keyframe instead.
            c.droppedFrames += c.flvQueue.frame_queue.size();
            std::queue<output_frame>().swap(c.flvQueue.frame_queue);
            if (!key) {
                c.droppedFrames++;
                c.dropUntilKey = true;
            }
            dropped = c.droppedFrames;
        }
        if (key || !c.dropUntilKey)
            c.flvQueue.frame_queue.push(f); // copy (queue item is small: one frame's worth)
    }
    pthread_mutex_unlock(&c.flvQueue.mutex);
    if (dropped)
        fprintf(stderr, "FlvPush[%d]: queue overflow, flushed to next keyframe (%lu frames dropped total)\n",
                channel, dropped);
}

void flvPushDiscontinuity(int channel) {
    if (channel < 0 || channel >= FLV_CH_COUNT) return;
    if (!flvPushActive(channel)) return;
    ChannelState &c = g_ch[channel];
    pthread_mutex_lock(&c.flvQueue.mutex);
    c.droppedFrames += c.flvQueue.frame_queue.size();
    std::queue<output_frame>().swap(c.flvQueue.frame_queue);
    c.dropUntilKey = true;
    pthread_mutex_unlock(&c.flvQueue.mutex);
}

// A new connection must not inherit audio queued for the previous one. The
// Opus track is stamped on a fresh 20 ms grid, so up to MAX_OPUS_QUEUE_SIZE
// (2 s) of stale packets drained at connect land that far ahead of the video
// clock and stay there; ms logs the resulting >1000 ms A/V skew. Video already
// flushes via flvPushDiscontinuity(); audio did not, so drop it here too.
static void clearAudioQueues(int channel) {
    if (channel < 0 || channel >= FLV_CH_COUNT) return;
    ChannelState &c = g_ch[channel];
    pthread_mutex_lock(&c.audioQueue.mutex);
    std::queue<output_frame>().swap(c.audioQueue.frame_queue);
    pthread_mutex_unlock(&c.audioQueue.mutex);
    pthread_mutex_lock(&c.opusQueue.mutex);
    std::queue<output_frame>().swap(c.opusQueue.frame_queue);
    pthread_mutex_unlock(&c.opusQueue.mutex);
}

// AAC fan-out, same per-active-channel pattern as flvPushEnqueue.
// Frame format: 7-byte ADTS header + raw AAC payload (see audio comment block).
void flvPushEnqueueAudio(int channel, const output_frame &f) {
    if (channel < 0 || channel >= FLV_CH_COUNT) return;
    if (!flvPushActive(channel)) return;
    ChannelState &c = g_ch[channel];
    pthread_mutex_lock(&c.audioQueue.mutex);
    c.audioQueue.frame_queue.push(f);
    while (c.audioQueue.frame_queue.size() > MAX_AAC_QUEUE_SIZE) c.audioQueue.frame_queue.pop();
    pthread_mutex_unlock(&c.audioQueue.mutex);
}

// Set by main() once it knows whether the AAC->Opus transcode is live.
static bool g_opusEnabled = false;
void flvPushSetOpusEnabled(bool enabled) { g_opusEnabled = enabled; }

// Push a raw Opus packet (TOC byte first) for the type-10 track; same fan-out
// and bounding as flvPushEnqueueAudio.
void flvPushEnqueueOpus(int channel, const output_frame &f) {
    if (channel < 0 || channel >= FLV_CH_COUNT) return;
    if (!flvPushActive(channel)) return;
    ChannelState &c = g_ch[channel];
    pthread_mutex_lock(&c.opusQueue.mutex);
    c.opusQueue.frame_queue.push(f);
    while (c.opusQueue.frame_queue.size() > MAX_OPUS_QUEUE_SIZE) c.opusQueue.frame_queue.pop();
    pthread_mutex_unlock(&c.opusQueue.mutex);
}

static int connectTo(const std::string &host, int port) {
    struct addrinfo hints, *res = nullptr;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    char portStr[16];
    snprintf(portStr, sizeof(portStr), "%d", port);
    if (getaddrinfo(host.c_str(), portStr, &hints, &res) != 0 || !res) return -1;
    int fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (fd < 0) { freeaddrinfo(res); return -1; }
    if (connect(fd, res->ai_addr, res->ai_addrlen) != 0) {
        close(fd);
        freeaddrinfo(res);
        return -1;
    }
    freeaddrinfo(res);
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    // Bound each send: a peer that stops reading (a half-open TCP, ms restarted)
    // otherwise blocks write() forever, the video queue overflows for hours and
    // the Go client never re-CONNECTs. A timed-out write fails the push, which
    // redials (observed live 2026-09-30).
    struct timeval sndto = { 5, 0 };
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &sndto, sizeof(sndto));
    return fd;
}

// A push thread that loses its peer re-dials; a newer CONNECT (generation) or a
// DISCONNECT (wantConnected) always wins over the retry.
static void doConnect(int channel, const std::string &host, int port, const std::string &streamName);

// Serializes connection setup/teardown: retry threads race the FIFO control
// thread, and the generation/activeFd handoff assumes one setup at a time.
static pthread_mutex_t g_connectMutex = PTHREAD_MUTEX_INITIALIZER;

#define FLV_RETRY_INTERVAL_MS 1000

struct RetryArg {
    int channel;
    unsigned generation;
    std::string host;
    int port;
    std::string streamName;
};

static void *retryThreadMain(void *arg) {
    RetryArg *ra = (RetryArg *)arg;
    ChannelState &c = g_ch[ra->channel];
    usleep(FLV_RETRY_INTERVAL_MS * 1000);
    pthread_mutex_lock(&c.stateMutex);
    bool still = (c.generation == ra->generation && c.wantConnected);
    pthread_mutex_unlock(&c.stateMutex);
    if (still) {
        fprintf(stderr, "FlvPush[%d]: reconnecting to %s:%d streamName=%s\n",
                ra->channel, ra->host.c_str(), ra->port, ra->streamName.c_str());
        doConnect(ra->channel, ra->host, ra->port, ra->streamName);
    }
    delete ra;
    return nullptr;
}

static void scheduleReconnect(int channel, unsigned generation,
                              const std::string &host, int port,
                              const std::string &streamName) {
    RetryArg *ra = new RetryArg{channel, generation, host, port, streamName};
    pthread_t t;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_create(&t, &attr, retryThreadMain, (void *)ra);
    pthread_attr_destroy(&attr);
}

static void *pushThreadMain(void *arg) {
    PushThreadArg *pa = (PushThreadArg *)arg;
    int channel = pa->channel;
    unsigned myGeneration = pa->generation;
    delete pa;
    ChannelState &c = g_ch[channel];

    int fd = c.activeFd;
    std::string streamName = c.streamName;

    std::vector<unsigned char> out;
    out.reserve(65536);
    bool haveSps = false, havePps = false, sentSeqHeader = false;
    std::vector<unsigned char> sps, pps;
    bool haveVps = false;
    std::vector<unsigned char> vps;
    // One AAC sequence header per connection, from the cached ASC if known.
    bool sentAacSeqHeader = false;
    unsigned char asc[2] = {0, 0};
    uint64_t bytesWritten = 0;
    bool ok = true;

    // Set after the initial write, which already carries a sync pair.
    double lastSyncTime = 0;
    double lastStatsTime = nowSeconds();
    // This connection's own no-video timer (see the empty-queue branch below).
    // It must start now, not inherit the previous connection's: a channel that
    // was idle >20 s (the grid tile stopped) would otherwise exit the bridge on
    // the next CONNECT before the first frame arrived.
    double lastFrameSec = nowSeconds();
    int emptyPolls = 0;

    // Tag timestamps and trailer elapsed are relative to this connection (each
    // reconnect is a new stream); longer-lived clocks are rejected (docs/flv-bridge.md).
    double connectionStart = nowSeconds();
    double elapsed = nowSeconds() - connectionStart;

    // Fallback Opus PTS: a steady 20 ms grid (re-anchored on dropouts); Opus
    // arrives in bursts and bursty stamps garble web-live audio.
    long opusPtsIndex = -1;

    // Audio capture-time stamps (ring PTS = monotonic ms) mapped onto the
    // connection clock. Audio and video each get their OWN anchor at their first
    // sent frame: their ring PTS come from different publish points (AAC at
    // publish, video at encode submit) and can differ by up to a second on some
    // models. A shared anchor then made whichever track went second inherit that
    // epoch error for the whole connection, which ms logs as a >1000 ms A/V skew.
    bool ptsAnchored = false;
    uint32_t ptsBase = 0;
    double ptsBaseElapsed = 0.0;
    auto audioElapsed = [&](uint32_t pts) -> double {
        double nowE = nowSeconds() - connectionStart;
        double e = ptsBaseElapsed + (double)(int32_t)(pts - ptsBase) / 1000.0;
        if (!ptsAnchored || e < nowE - 3.0) {
            ptsAnchored = true;
            ptsBase = pts;
            ptsBaseElapsed = nowE;
            return nowE;
        }
        if (e > nowE) {          // anchor frame was late: pull the anchor back
            ptsBaseElapsed -= e - nowE;
            return nowE;
        }
        return e;
    };

    // Video has its own anchor so an audio/video ring-PTS epoch difference never
    // appears as A/V skew; each track then advances by its own real-time PTS.
    bool vAnchored = false;
    uint32_t vPtsBase = 0;
    double vBaseElapsed = 0.0;
    auto videoElapsed = [&](uint32_t pts) -> double {
        double nowE = nowSeconds() - connectionStart;
        double e = vBaseElapsed + (double)(int32_t)(pts - vPtsBase) / 1000.0;
        if (!vAnchored || e < nowE - 3.0) {
            vAnchored = true;
            vPtsBase = pts;
            vBaseElapsed = nowE;
            return nowE;
        }
        if (e > nowE) {
            vBaseElapsed -= e - nowE;
            return nowE;
        }
        return e;
    };

    // Opus PTS clock: the transcoder's own 20 ms sample grid, mapped through the
    // shared capture anchor. It must NOT go through audioElapsed()'s wall-clock
    // clamp: when the Opus PTS leads nowE that returned one identical nowE for
    // every packet, collapsing a whole 64 ms AAC window onto a single stamp,
    // which garbled Protect's low-latency live audio.
    bool opusAnchored = false;
    double opusPrevElapsed = 0.0;

    // FLV header: version 1, flags 0x07 (real UniFi cameras set both bits even
    // video-only), header size 9, PreviousTagSize0=0.
    put_bytes(out, (const unsigned char *)"FLV", 3);
    put_u8(out, 1);
    put_u8(out, 0x07);
    put_u32(out, 9);
    put_u32(out, 0);

    // A cached ASC fills onMetaData's audio fields; a first connection declares
    // hasAudio=false.
    pthread_mutex_lock(&c.stateMutex);
    bool haveCachedAscLocal = c.haveCachedAsc;
    if (haveCachedAscLocal) { asc[0] = c.cachedAsc[0]; asc[1] = c.cachedAsc[1]; }
    pthread_mutex_unlock(&c.stateMutex);
    double metaAudioChannels = 0, metaAudioFrequency = 0;
    if (haveCachedAscLocal) {
        uint8_t sfi = ((asc[0] & 0x07) << 1) | (asc[1] >> 7);
        uint8_t chCfg = (asc[1] >> 3) & 0x0F;
        metaAudioFrequency = kAdtsSampleRateTable[sfi & 0x0F];
        metaAudioChannels = chCfg;
    }
    // Use measured fps from a prior connection if available, else videoFps.
    pthread_mutex_lock(&c.stateMutex);
    double measuredFpsLocal = c.cachedMeasuredFps;
    pthread_mutex_unlock(&c.stateMutex);
    double effectiveFps = measuredFpsLocal > 0 ? measuredFpsLocal : c.videoFps;
    std::vector<unsigned char> meta = buildOnMetaData(streamName,
        c.channelId, c.streamId, c.videoBandwidth, effectiveFps, c.videoWidth, c.videoHeight,
        haveCachedAscLocal, metaAudioChannels, metaAudioFrequency);
    writeFlvTag(out, 18, meta, (uint32_t)(elapsed * 1000.0));
    writeTimestampTrailer(out, false, elapsed);

    // onMpma then onClockSync in this SAME initial write, before any cached
    // seq headers, matching a real G3's connection-start byte order.
    double wallNowInit = epochMillis();
    std::vector<unsigned char> mpmaInit = buildOnMpma();
    writeFlvTag(out, 18, mpmaInit, (uint32_t)(elapsed * 1000.0));
    writeTimestampTrailer(out, false, elapsed);
    std::vector<unsigned char> csInit = buildOnClockSync((double)(elapsed * 1000.0), wallNowInit);
    writeFlvTag(out, 18, csInit, (uint32_t)(elapsed * 1000.0));
    writeTimestampTrailer(out, false, elapsed);

    // If the parameter sets are cached from a prior connection, append the
    // sequence header here so it ships in the same write() as the FLV
    // header/onMetaData. HEVC also needs its VPS.
    pthread_mutex_lock(&c.stateMutex);
    bool haveCached = c.haveCachedSpsPps;
    if (haveCached) { sps = c.cachedSps; pps = c.cachedPps; }
    bool haveCachedVps = !c.cachedVps.empty();
    if (haveCachedVps) vps = c.cachedVps;
    pthread_mutex_unlock(&c.stateMutex);
    bool hevcConn = (channelCodec(channel) == FLV_CODEC_H265);
    if (haveCached && (!hevcConn || haveCachedVps)) {
        std::vector<unsigned char> seq = hevcConn
            ? buildHevcSequenceHeader(vps, sps, pps)
            : buildAvcSequenceHeader(sps, pps);
        writeFlvTag(out, 9, seq, (uint32_t)(elapsed * 1000.0));
        writeTimestampTrailer(out, true, elapsed);
        haveSps = havePps = sentSeqHeader = true;
        if (hevcConn) haveVps = true;
    }

    uint32_t lastAudioMs = 0;
    uint32_t lastOpusMs = 0;

    // Cached ASC; the AAC trailer marker is its sample rate (16000), not 90000.
    if (haveCachedAscLocal) {
        std::vector<unsigned char> aacSeq = buildAacSequenceHeaderTag(asc);
        uint32_t ms = monotonicMs(lastAudioMs, (uint32_t)(elapsed * 1000.0));
        writeFlvTag(out, 8, aacSeq, ms);
        writeTimestampTrailerClock(out, 0x003E80, 16000.0, ms / 1000.0);
        sentAacSeqHeader = true;
    }

    // Opus (type 10) config tag 0xcf 00 03 02 at connection start, as real
    // cameras send; the web/desktop live view is Opus-only.
    // ms orders the AAC and Opus tags of a connection as one audio sequence (a 1 ms
    // step back between the tracks terminates it), so they share one guard and the
    // initial tags are whole-ms through it too.
    if (g_opusEnabled) {
        unsigned char opusCfg[4] = {0xcf, 0x00, 0x03, 0x02};
        std::vector<unsigned char> cfg(opusCfg, opusCfg + 4);
        uint32_t ms = monotonicMs(lastAudioMs, (uint32_t)(elapsed * 1000.0));
        writeFlvTag(out, 10, cfg, ms);
        writeTimestampTrailerClock(out, 0x00BB80, 48000.0, ms / 1000.0);
        lastAudioMs = ms;
    }

    hexDump(channel, "initial write (header+onMetaData+onMpma+onClockSync[+seqHeader])", out.data(), out.size());
    ok = writeAll(fd, out.data(), out.size());
    if (ok) bytesWritten += out.size();
    lastSyncTime = nowSeconds();
    // Per-5s video timing stats.
    unsigned long stFrames = 0, stDup = 0, stBunch = 0;
    uint32_t stLastMs = 0, stMaxGap = 0;
    bool stHaveLast = false;
    size_t stMaxDepth = 0;
    double stMaxWrite = 0.0;

    while (ok && c.generation == myGeneration) {
        if (!peerStillAlive(fd)) {
            fprintf(stderr, "FlvPush[%d]: peer gone (recv detected close/error), tearing down\n", channel);
            ok = false;
            break;
        }

        // Drain pending AAC frames each iteration, interleaved with video.
        for (;;) {
            output_frame af;
            bool gotAudio = false;
            pthread_mutex_lock(&c.audioQueue.mutex);
            if (!c.audioQueue.frame_queue.empty()) {
                af = std::move(c.audioQueue.frame_queue.front());
                c.audioQueue.frame_queue.pop();
                gotAudio = true;
            }
            pthread_mutex_unlock(&c.audioQueue.mutex);
            if (!gotAudio) break;
            if (!adtsSyncWordOk(af.frame.data(), af.frame.size())) continue;

            if (!sentAacSeqHeader) {
                uint8_t sfi, chCfg;
                parseAdtsHeader(af.frame.data(), &sfi, &chCfg);
                buildAudioSpecificConfig(sfi, chCfg, asc);
                pthread_mutex_lock(&c.stateMutex);
                c.cachedAsc[0] = asc[0]; c.cachedAsc[1] = asc[1];
                c.haveCachedAsc = true;
                pthread_mutex_unlock(&c.stateMutex);
                std::vector<unsigned char> aacSeq = buildAacSequenceHeaderTag(asc);
                double seqElapsed = audioElapsed(af.time);
                uint32_t seqMs = monotonicMs(lastAudioMs, (uint32_t)(seqElapsed * 1000.0));
                seqElapsed = seqMs / 1000.0;
                out.clear();
                writeFlvTag(out, 8, aacSeq, seqMs);
                writeTimestampTrailerClock(out, 0x003E80, 16000.0, seqElapsed);
                ok = writeAll(fd, out.data(), out.size());
                if (!ok) break;
                bytesWritten += out.size();
                sentAacSeqHeader = true;
            }

            // Same capture-time basis as video (shared anchor keeps A/V aligned).
            double aTagElapsed = audioElapsed(af.time);
            uint32_t aTagMs = monotonicMs(lastAudioMs, (uint32_t)(aTagElapsed * 1000.0));
            aTagElapsed = aTagMs / 1000.0;   // whole-ms trailer: AAC and Opus never cross

            const unsigned char *rawAac = af.frame.data() + 7;
            size_t rawLen = af.frame.size() - 7;
            // Muted: keep cadence, carry silence. The ring mic is mono; only
            // substitute for mono so a stereo decoder isn't fed a mono frame.
            if (g_audioMuted) {
                uint8_t sfi = 0, chCfg = 0;
                parseAdtsHeader(af.frame.data(), &sfi, &chCfg);
                if (chCfg == 1) {
                    rawAac = kSilentAacMono;
                    rawLen = sizeof(kSilentAacMono);
                }
            }
            std::vector<unsigned char> aacTag = buildAacRawTag(rawAac, rawLen);
            out.clear();
            writeFlvTag(out, 8, aacTag, aTagMs);
            writeTimestampTrailerClock(out, 0x003E80, 16000.0, aTagElapsed);
            ok = writeAll(fd, out.data(), out.size());
            if (!ok) break;
            bytesWritten += out.size();
        }
        if (!ok) break;

        // Drain the Opus track the same way; raw packet as tag data, 48000
        // trailer marker.
        for (;;) {
            output_frame ofr;
            bool gotOpus = false;
            pthread_mutex_lock(&c.opusQueue.mutex);
            if (!c.opusQueue.frame_queue.empty()) {
                ofr = std::move(c.opusQueue.frame_queue.front());
                c.opusQueue.frame_queue.pop();
                gotOpus = true;
            }
            pthread_mutex_unlock(&c.opusQueue.mutex);
            if (!gotOpus) break;
            double oTagElapsed;
            if (ofr.time != 0 && ptsAnchored) {
                // Steady 20 ms grid from the transcoder's PTS, through the shared
                // capture anchor; deliberately not wall-clamped so the packets of
                // one AAC window keep distinct, increasing stamps.
                oTagElapsed = ptsBaseElapsed + (double)(int32_t)(ofr.time - ptsBase) / 1000.0;
                if (!opusAnchored) { opusAnchored = true; opusPrevElapsed = oTagElapsed; }
                if (oTagElapsed < opusPrevElapsed) oTagElapsed = opusPrevElapsed;
                opusPrevElapsed = oTagElapsed;
            } else {
                double nowE = nowSeconds() - connectionStart;
                if (opusPtsIndex < 0) {
                    opusPtsIndex = (long)(nowE * 50.0);          // 20 ms grid
                } else if ((double)opusPtsIndex / 50.0 < nowE - 0.25) {
                    opusPtsIndex = (long)(nowE * 50.0);          // dropped behind: re-anchor
                }
                oTagElapsed = (double)opusPtsIndex / 50.0;
                opusPtsIndex++;
            }
            // The transcode lags the ring by ~one 64 ms AAC window, so a plain
            // monotonic guard against the (already-sent) AAC stamp pinned every
            // Opus packet of a window to one timestamp - bunchy stamps that
            // garble Protect's low-latency live audio. Keep the Opus ahead of the
            // AAC but advance it on its own steady 20 ms grid.
            uint32_t oTagMs = (uint32_t)(oTagElapsed * 1000.0);
            if (oTagMs < lastAudioMs) oTagMs = lastAudioMs;
            if (lastOpusMs && oTagMs < lastOpusMs + 20) oTagMs = lastOpusMs + 20;
            lastOpusMs = oTagMs;
            lastAudioMs = oTagMs;
            oTagElapsed = oTagMs / 1000.0;
            out.clear();
            writeFlvTag(out, 10, ofr.frame, oTagMs);
            writeTimestampTrailerClock(out, 0x00BB80, 48000.0, oTagElapsed);
            ok = writeAll(fd, out.data(), out.size());
            if (!ok) break;
            bytesWritten += out.size();
        }
        if (!ok) break;

        output_frame f;
        bool got = false;
        pthread_mutex_lock(&c.flvQueue.mutex);
        if (!c.flvQueue.frame_queue.empty()) {
            if (c.flvQueue.frame_queue.size() > stMaxDepth)
                stMaxDepth = c.flvQueue.frame_queue.size();
            f = std::move(c.flvQueue.frame_queue.front());
            c.flvQueue.frame_queue.pop();
            got = true;
        }
        pthread_mutex_unlock(&c.flvQueue.mutex);
        // Self-heal: a connected channel with no video for 20 s means the ring
        // reader or the peer is wedged (audio can still flow, so the reader's
        // own watchdog stays quiet). Exit so watchdog.sh restarts the bridge -
        // without this the only recovery was a manual restart (hours of
        // audio-only, 2026-09-30).
        if (!got) {
            double nowS = nowSeconds();
            if (nowS - lastFrameSec > 20.0) {
                fprintf(stderr, "FlvPush[%d]: no video for 20s while connected, exiting for a restart\n",
                        channel);
                fflush(stderr);
                // _exit: other push threads can still be allocating, and exit()
                // running their destructors under them aborts with bad_alloc
                // (observed 2026-11-21). The watchdog restarts the process.
                _exit(1);
            }
            emptyPolls++;
            if (emptyPolls % 400 == 0) {
                fprintf(stderr, "FlvPush[%d]: gen %u still waiting on empty queue (%d polls)\n",
                        channel, myGeneration, emptyPolls);
            }
            usleep(5000);
            continue;
        }
        lastFrameSec = nowSeconds();

        std::vector<std::pair<size_t, size_t>> spans;
        splitAnnexB(f.frame, spans);
        if (spans.empty()) continue;

        for (size_t s = 0; ok && s < spans.size(); s++) {
            const unsigned char *nal = f.frame.data() + spans[s].first;
            size_t len = spans[s].second - spans[s].first;
            if (len == 0) continue;
            unsigned char hdr = nal[0];
            bool hevc = (channelCodec(channel) == FLV_CODEC_H265);
            bool forceKey = false; // HEVC VPS/SPS/PPS are emitted inline as key NALs
            // A changed parameter set (e.g. mediad restarted with new geometry)
            // re-sends the sequence header; else the controller keeps decoding
            // with the old one.
            if (hevc) {
                // Cache each parameter set for the hvcC, and ALSO emit it inline
                // as a key NAL tag: ms identifies HEVC from the tag stream (a
                // native G5 stores the VPS/SPS/PPS as raw NALs), and a replayed
                // hvcC alone is not enough for it.
                if (hevcNalIsVps(hdr)) {
                    if (haveVps && (vps.size() != len || memcmp(vps.data(), nal, len) != 0))
                        sentSeqHeader = false;
                    vps.assign(nal, nal + len);
                    haveVps = true;
                    pthread_mutex_lock(&c.stateMutex);
                    c.cachedVps = vps;
                    pthread_mutex_unlock(&c.stateMutex);
                    forceKey = true;
                } else if (hevcNalIsSps(hdr)) {
                    if (haveSps && (sps.size() != len || memcmp(sps.data(), nal, len) != 0))
                        sentSeqHeader = false;
                    sps.assign(nal, nal + len);
                    haveSps = true;
                    pthread_mutex_lock(&c.stateMutex);
                    c.cachedSps = sps;
                    c.haveCachedSpsPps = havePps;
                    pthread_mutex_unlock(&c.stateMutex);
                    forceKey = true;
                } else if (hevcNalIsPps(hdr)) {
                    if (havePps && (pps.size() != len || memcmp(pps.data(), nal, len) != 0))
                        sentSeqHeader = false;
                    pps.assign(nal, nal + len);
                    havePps = true;
                    pthread_mutex_lock(&c.stateMutex);
                    c.cachedPps = pps;
                    c.haveCachedSpsPps = haveSps;
                    pthread_mutex_unlock(&c.stateMutex);
                    forceKey = true;
                }
            } else {
                if (nalIsSps(hdr)) {
                    if (haveSps && (sps.size() != len || memcmp(sps.data(), nal, len) != 0)) {
                        sentSeqHeader = false;
                        fprintf(stderr, "FlvPush[%d]: SPS changed, re-sending sequence header\n", channel);
                    }
                    sps.assign(nal, nal + len);
                    haveSps = true;
                    pthread_mutex_lock(&c.stateMutex);
                    c.cachedSps = sps;
                    c.haveCachedSpsPps = havePps;
                    pthread_mutex_unlock(&c.stateMutex);
                    continue;
                }
                if (nalIsPps(hdr)) {
                    if (havePps && (pps.size() != len || memcmp(pps.data(), nal, len) != 0))
                        sentSeqHeader = false;
                    pps.assign(nal, nal + len);
                    havePps = true;
                    pthread_mutex_lock(&c.stateMutex);
                    c.cachedPps = pps;
                    c.haveCachedSpsPps = haveSps;
                    pthread_mutex_unlock(&c.stateMutex);
                    continue;
                }
            }

            // Capture time, forced strictly increasing: equal timestamps get a
            // frame dropped downstream, which smears until the next IDR.
            double tagElapsed = videoElapsed(f.time);
            uint32_t tagMs = (uint32_t)(tagElapsed * 1000.0);
            if (stHaveLast && (int32_t)(tagMs - stLastMs) <= 0) {
                tagMs = stLastMs + 1;
                tagElapsed = (double)tagMs / 1000.0;
            }

            // Stats line on its own 5 s timer.
            if (nowSeconds() - lastStatsTime >= 5.0) {
                lastStatsTime = nowSeconds();
                fprintf(stderr, "FlvPush[%d]: 5s video: frames=%lu dupTs=%lu bunched<10ms=%lu "
                        "maxGap=%ums maxQueue=%zu maxWrite=%.0fms\n",
                        channel, stFrames, stDup, stBunch, stMaxGap, stMaxDepth,
                        stMaxWrite * 1000.0);
                stFrames = stDup = stBunch = 0;
                stMaxGap = 0;
                stMaxDepth = 0;
                stMaxWrite = 0.0;
            }

            // onClockSync before every IDR, as a G3 does: the recorder opens a
            // seekable index point there. 10 s fallback.
            if ((hevc ? hevcNalIsIdr(hdr) : nalIsIdr(hdr)) ||
                nowSeconds() - lastSyncTime >= 10.0) {
                lastSyncTime = nowSeconds();
                double wallNow = epochMillis();
                std::vector<unsigned char> sync;
                std::vector<unsigned char> cs = buildOnClockSync((double)tagMs, wallNow);
                writeFlvTag(sync, 18, cs, tagMs);
                writeTimestampTrailer(sync, false, tagElapsed);
                std::vector<unsigned char> mpma = buildOnMpma();
                writeFlvTag(sync, 18, mpma, tagMs);
                writeTimestampTrailer(sync, false, tagElapsed);
                hexDump(channel, "sync tag (onClockSync+onMpma)", sync.data(), sync.size(),
                        dumpPathFor(channel, true));
                ok = writeAll(fd, sync.data(), sync.size());
                if (!ok) break;
                bytesWritten += sync.size();
            }

            if (!sentSeqHeader) {
                if (hevc) {
                    if (!haveVps || !haveSps || !havePps) continue;
                } else if (!haveSps || !havePps) {
                    continue; // wait for the parameter sets before emitting anything
                }
                std::vector<unsigned char> seq = hevc
                    ? buildHevcSequenceHeader(vps, sps, pps)
                    : buildAvcSequenceHeader(sps, pps);
                out.clear();
                writeFlvTag(out, 9, seq, tagMs);
                writeTimestampTrailer(out, true, tagElapsed);
                ok = writeAll(fd, out.data(), out.size());
                if (!ok) break;
                bytesWritten += out.size();
                sentSeqHeader = true;
            }

            bool key = forceKey || (hevc ? hevcNalIsIdr(hdr) : nalIsIdr(hdr));
            std::vector<unsigned char> tagData = hevc
                ? buildHevcNaluTag(nal, len, key)
                : buildNaluTag(nal, len, key);
            out.clear();
            writeFlvTag(out, 9, tagData, tagMs);
            writeTimestampTrailer(out, true, tagElapsed);
            if (stHaveLast) {
                uint32_t gap = tagMs - stLastMs;
                if (gap == 0) stDup++;
                if (gap < 10) stBunch++;
                if (gap > stMaxGap) stMaxGap = gap;
            }
            stHaveLast = true;
            stLastMs = tagMs;
            stFrames++;
            double wt0 = nowSeconds();
            ok = writeAll(fd, out.data(), out.size());
            if (nowSeconds() - wt0 > stMaxWrite) stMaxWrite = nowSeconds() - wt0;
            if (!ok) break;
            bytesWritten += out.size();
        }
    }

    fprintf(stderr, "FlvPush[%d]: push thread for gen %u ending, bytes=%llu sentSeqHeader=%d\n",
            channel, myGeneration, (unsigned long long)bytesWritten, sentSeqHeader ? 1 : 0);

    pthread_mutex_lock(&c.stateMutex);
    bool shouldRetry = false;
    if (c.generation == myGeneration) {
        close(c.activeFd);
        c.activeFd = -1;
        c.streamName.clear();
        // Ended on its own (peer gone / write failure), not superseded: re-dial
        // with the streamName captured above.
        shouldRetry = c.wantConnected && !c.host.empty();
    }
    int retryPort = c.port;
    std::string retryHost = c.host;
    pthread_mutex_unlock(&c.stateMutex);

    if (shouldRetry) {
        scheduleReconnect(channel, myGeneration, retryHost, retryPort, streamName);
    }
    return nullptr;
}

static void doConnect(int channel, const std::string &host, int port, const std::string &streamName) {
    pthread_mutex_lock(&g_connectMutex);
    ChannelState &c = g_ch[channel];

    // Record the dial target + desired state up front so a failed connect (or
    // a later peer-gone) can retry the exact same destination.
    pthread_mutex_lock(&c.stateMutex);
    c.host = host;
    c.port = port;
    c.streamName = streamName;
    c.wantConnected = true;
    pthread_mutex_unlock(&c.stateMutex);

    int fd = connectTo(host, port);
    if (fd < 0) {
        fprintf(stderr, "FlvPush[%d]: connect to %s:%d failed: %s (will retry)\n",
                channel, host.c_str(), port, strerror(errno));
        pthread_mutex_unlock(&g_connectMutex);
        // Re-arm a retry; it re-checks wantConnected/generation itself.
        pthread_mutex_lock(&c.stateMutex);
        unsigned gen = c.generation;
        pthread_mutex_unlock(&c.stateMutex);
        scheduleReconnect(channel, gen, host, port, streamName);
        return;
    }

    pthread_mutex_lock(&c.stateMutex);
    if (c.activeFd >= 0) {
        // Close here: the old thread only closes activeFd while generation still
        // matches, and shutdown() alone does not release the fd.
        shutdown(c.activeFd, SHUT_RDWR);
        close(c.activeFd);
        c.activeFd = -1; // also signal old push thread's generation check to fail on next loop
    }
    c.generation++;
    unsigned myGeneration = c.generation;
    c.activeFd = fd;
    c.streamName = streamName;
    pthread_mutex_unlock(&c.stateMutex);
    pthread_mutex_unlock(&g_connectMutex);

    /* New connection: drop the previous session's queued frames and resume on
     * the next keyframe. Without this the controller sees stale P frames before
     * the forced IDR, which makes the start look slow, especially on HIGH.
     * The audio/Opus queues are cleared too: unlike video they are stamped on a
     * fresh 20 ms grid, so stale packets would jump the audio clock seconds
     * ahead of video for the life of the connection. */
    flvPushDiscontinuity(channel);
    clearAudioQueues(channel);

    PushThreadArg *pa = new PushThreadArg{channel, myGeneration};
    pthread_t t;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_create(&t, &attr, pushThreadMain, (void *)pa);
    pthread_attr_destroy(&attr);
}

static void doDisconnect(int channel) {
    pthread_mutex_lock(&g_connectMutex);
    ChannelState &c = g_ch[channel];
    pthread_mutex_lock(&c.stateMutex);
    // Stop pending reconnect; an explicit DISCONNECT must not be undone by retry.
    c.wantConnected = false;
    if (c.activeFd >= 0) {
        // Same fd handling as doConnect(): close directly, then orphan the thread.
        shutdown(c.activeFd, SHUT_RDWR);
        close(c.activeFd);
        c.generation++; // orphan the running push thread; it will notice and exit
        c.activeFd = -1;
        c.streamName.clear();
    }
    pthread_mutex_unlock(&c.stateMutex);
    pthread_mutex_unlock(&g_connectMutex);
    // Don't hold a disconnected channel's audio for hours; the next CONNECT
    // clears it again in case this ran while the peer was already gone.
    clearAudioQueues(channel);
}

static bool parseChannel(const char *s, int *channel) {
    if (strcmp(s, "high") == 0) { *channel = FLV_CH_HIGH; return true; }
    if (strcmp(s, "low") == 0) { *channel = FLV_CH_LOW; return true; }
    if (strcmp(s, "medium") == 0) { *channel = FLV_CH_MED; return true; }
    return false;
}

static void *ctlThreadMain(void *) {
    unlink(FLV_PUSH_FIFO);
    if (mkfifo(FLV_PUSH_FIFO, 0600) != 0 && errno != EEXIST) {
        fprintf(stderr, "FlvPush: mkfifo %s failed: %s\n", FLV_PUSH_FIFO, strerror(errno));
        return nullptr;
    }
    for (;;) {
        // Blocking open-for-read; a FIFO reader sees EOF when the writer
        // closes, so loop and reopen.
        FILE *f = fopen(FLV_PUSH_FIFO, "r");
        if (!f) { usleep(200000); continue; }
        char line[512];
        while (fgets(line, sizeof(line), f)) {
            size_t l = strlen(line);
            while (l > 0 && (line[l - 1] == '\n' || line[l - 1] == '\r')) line[--l] = 0;
            if (strncmp(line, "CONNECT ", 8) == 0) {
                char hostport[256], streamName[128], chanStr[16];
                if (sscanf(line + 8, "%255s %127s %15s", hostport, streamName, chanStr) == 3) {
                    int channel;
                    if (!parseChannel(chanStr, &channel)) {
                        fprintf(stderr, "FlvPush: CONNECT with unknown channel '%s'\n", chanStr);
                        continue;
                    }
                    std::string hp(hostport);
                    size_t colon = hp.rfind(':');
                    if (colon != std::string::npos) {
                        std::string host = hp.substr(0, colon);
                        int port = atoi(hp.c_str() + colon + 1);
                        fprintf(stderr, "FlvPush[%d]: CONNECT %s:%d streamName=%s\n", channel, host.c_str(), port, streamName);
                        doConnect(channel, host, port, streamName);
                    }
                }
            } else if (strncmp(line, "DISCONNECT", 10) == 0) {
                char chanStr[16];
                if (sscanf(line + 10, "%15s", chanStr) == 1) {
                    int channel;
                    if (parseChannel(chanStr, &channel)) {
                        fprintf(stderr, "FlvPush[%d]: DISCONNECT\n", channel);
                        doDisconnect(channel);
                    }
                }
            } else if (strncmp(line, "MUTE", 4) == 0 &&
                       (line[4] == 0 || line[4] == ' ')) {
                const char *arg = line + 4;
                while (*arg == ' ') arg++;
                bool on = (strncasecmp(arg, "on", 2) == 0);
                bool off = (strncasecmp(arg, "off", 3) == 0);
                if (on || off) {
                    g_audioMuted = on ? 1 : 0;
                    fprintf(stderr, "FlvPush: mic %s (controller audio volume)\n",
                            on ? "muted" : "unmuted");
                }
            } else if (strncmp(line, "CODEC ", 6) == 0) {
                char chanStr[16], codecStr[16];
                if (sscanf(line + 6, "%15s %15s", chanStr, codecStr) == 2) {
                    int channel;
                    if (parseChannel(chanStr, &channel)) {
                        int codec = (strncasecmp(codecStr, "h265", 4) == 0)
                                        ? FLV_CODEC_H265 : FLV_CODEC_H264;
                        flvPushSetChannelCodec(channel, codec);
                        fprintf(stderr, "FlvPush[%d]: CODEC %s\n", channel,
                                codec == FLV_CODEC_H265 ? "h265" : "h264");
                    }
                }
            }
        }
        fclose(f);
    }
    return nullptr;
}

void flvPushSetChannelCodec(int channel, int codec) {
    if (channel < 0 || channel >= FLV_CH_COUNT) return;
    if (codec != FLV_CODEC_H264 && codec != FLV_CODEC_H265) return;
    pthread_mutex_lock(&g_codecMutex);
    g_channelCodec[channel] = codec;
    pthread_mutex_unlock(&g_codecMutex);
}

void flvPushSetHighResolution(unsigned width, unsigned height) {
    if (width > 0 && height > 0) {
        g_highWidth = width;
        g_highHeight = height;
    }
}

void flvPushSetHighBandwidth(unsigned bps) {
    if (bps > 0)
        g_highBandwidth = bps;
}

void flvPushInit() {
    // A write to a peer-closed socket would otherwise kill the process (SIGPIPE).
    signal(SIGPIPE, SIG_IGN);

    if (!g_initDone) {
        ChannelState &high = g_ch[FLV_CH_HIGH];
        pthread_mutex_init(&high.flvQueue.mutex, NULL);
        pthread_mutex_init(&high.stateMutex, NULL);
        high.activeFd = -1;
        high.generation = 0;
        high.haveCachedSpsPps = false;
        // video1 (streamId 1); geometry and bitrate come from the model table.
        high.channelId = 0; high.streamId = 1;
        high.videoBandwidth = g_highBandwidth; high.videoFps = kEncoderFps;
        high.videoWidth = g_highWidth; high.videoHeight = g_highHeight;
        high.cachedMeasuredFps = 0;

        ChannelState &low = g_ch[FLV_CH_LOW];
        pthread_mutex_init(&low.flvQueue.mutex, NULL);
        pthread_mutex_init(&low.stateMutex, NULL);
        low.activeFd = -1;
        low.generation = 0;
        low.haveCachedSpsPps = false;
        // Matches video2's declaration (streamId=2); 640x360 is the real
        // low-res encoder output.
        low.channelId = 1; low.streamId = 2;
        low.videoBandwidth = 500000; low.videoFps = kLowFps;
        low.videoWidth = 640; low.videoHeight = 360;
        low.cachedMeasuredFps = 0;

        ChannelState &med = g_ch[FLV_CH_MED];
        pthread_mutex_init(&med.flvQueue.mutex, NULL);
        pthread_mutex_init(&med.stateMutex, NULL);
        med.activeFd = -1;
        med.generation = 0;
        med.haveCachedSpsPps = false;
        // video3 (MED) aliases the real LOW output (see main.cpp); LQ/Auto
        // requests it, HQ uses video1.
        med.channelId = 2; med.streamId = 4;
        med.videoBandwidth = 500000; med.videoFps = kLowFps;
        med.videoWidth = 640; med.videoHeight = 360;
        med.cachedMeasuredFps = 0;

        for (int i = 0; i < FLV_CH_COUNT; i++) {
            pthread_mutex_init(&g_ch[i].audioQueue.mutex, NULL);
            pthread_mutex_init(&g_ch[i].opusQueue.mutex, NULL);
            g_ch[i].haveCachedAsc = false;
            g_ch[i].port = 0;
            g_ch[i].wantConnected = false;
        }

        g_initDone = true;
    }
    pthread_t t;
    pthread_create(&t, NULL, ctlThreadMain, NULL);
}
