// SPDX-License-Identifier: MPL-2.0
/* Voice AI for NBT Manager. It watches the steering wheel's voice button
 * (MOST FBlock 15). Two offline milestones, both without ASR, network or an
 * account:
 *  - `answer`: record while the button is held and play one of a few spoken
 *    Chinese phrases, chosen from how much was said (the original probe modes
 *    `loopback` and `probe` remain as settings).
 *  - `status` (default): a read-only car status report, modelled on the ID7
 *    assistants' `query_vehicle_status`. A signed, fixed allow-list of iDrive
 *    car-data properties is read; each value is parsed for a number and spoken
 *    digit by digit with pre-generated clips. A value that is missing or not a
 *    number is reported as such, never invented. Nothing is written to the
 *    car: no MOST tx, no diagnostics control, no SOME/IP writes.
 * C++11, no exceptions, no RTTI; nothing runs before main(). */
#include <poll.h>
#include <sys/socket.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <GLES2/gl2.h>

#include "answers.h"
#include "status_speech.h"
#include "nbt/app/audio_mix.hpp"
#include "nbt/app/audio_pcm.hpp"
#include "nbt/app/back_gesture.hpp"
#include "nbt/app/car_data.hpp"
#include "nbt/app/clock.hpp"
#include "nbt/app/lifecycle.hpp"
#include "nbt/app/log.hpp"
#include "nbt/app/video.hpp"
#include "nbt/controller/input.hpp"
#include "nbt/frontend/overlay.hpp"
#include "nbt/mic/input.hpp"
#include "nbt/most_wire.h"

namespace {

const uint32_t kFrameMs = 16;
const int kPanelWidth = 1280, kPanelHeight = 480;
const size_t kRingSamples = 32768u;  // 2 s of 16 kHz mono, power of two
const size_t kRingMask = kRingSamples - 1u;
/* Steering-wheel voice (PTT) button, from the NBT-AAD decoder:
 * MOST FBlock 0x15, instance 0x02, fkt 0x512, Status (op 0x0C), one byte:
 * 1 pressed, 0 released, 3 cancelled. The HMI treats >=750 ms as a long press. */
const uint8_t kMflFblock = 0x15;
const uint8_t kMflVoiceInst = 0x02;
const uint16_t kFktVoice = 0x0512;
const uint8_t kMostStatus = 0x0c;
const uint64_t kLongPressMs = 750;
/* A held button records at most four seconds; the answer stays on screen. */
const size_t kUtteranceSamples = 64000u;
const int64_t kVoiceThreshold = 300;
const uint64_t kAnswerShowMs = 4000;
const unsigned kMicRate = 16000;
/* A report is one prompt per item. MixPrompts concatenates clips inside one
 * begin()/end(), but the mixer's prompt ring holds only eight seconds, so the
 * items are paced by their own duration instead of being pushed all at once.
 * Without a mixer (desktop builds) no pacing is needed: all items are logged
 * over consecutive frames, which is what the tests read. */
const uint64_t kReportGapMs = 250;
const uint64_t kReportShowMs = 6000;
const size_t kCdsValueCap = 201u;
const size_t kNumberCap = 24u;
const unsigned kMaxDigits = 8;

enum Mode { kAnswer = 0, kLoopback = 1, kProbe = 2, kStatus = 3 };

/* Plain storage, no constructors: too large for the head unit's stack. */
int16_t g_utterance[kUtteranceSamples];
static const size_t kPcmCapacity = voice_ai::kMaxAnswerPcmBytes > voice_ai::kMaxClipPcmBytes
                                       ? voice_ai::kMaxAnswerPcmBytes
                                       : voice_ai::kMaxClipPcmBytes;
uint8_t g_pcm[kPcmCapacity];

/* The read-only allow-list. `key` is the JSON field whose number is spoken;
 * `label` is short printable ASCII for the 8x8 overlay font. Every name here
 * is also declared in the signed bridge-cds policy (release/package.args),
 * so NBT Manager never even subscribes to anything else. */
struct StatusItem {
  const char* name;
  const char* key;
  const char* label;
  int label_clip;
  int unit_clip;
};

static const StatusItem kStatusItems[] = {
    {"driving.odometer", "odometer", "ODO", voice_ai::kSLabelOdo, voice_ai::kSKm},
    {"sensors.fuel", "range", "RANGE", voice_ai::kSLabelRange, voice_ai::kSKm},
    {"sensors.temperatureExterior", "temperatureExterior", "EXT", voice_ai::kSLabelExt,
     voice_ai::kSDeg},
    {"sensors.temperatureInterior", "temperatureInterior", "INT", voice_ai::kSLabelInt,
     voice_ai::kSDeg},
    {"climate.driverSettings", "desiredTemperature", "AC", voice_ai::kSLabelAc,
     voice_ai::kSDeg},
    {"driving.speedActual", "speedActual", "SPD", voice_ai::kSLabelSpeed, voice_ai::kSKmh},
};
static const unsigned kStatusItemCount = sizeof(kStatusItems) / sizeof(kStatusItems[0]);

const unsigned kMaxItemClips = 32;
struct ItemClips {
  int ids[kMaxItemClips];
  unsigned count;
};
ItemClips g_items[kStatusItemCount];
char g_item_number[kStatusItemCount][kNumberCap];
bool g_item_available[kStatusItemCount];
char g_status_screen[64];

struct MonoRing {
  int16_t data[kRingSamples];
  volatile size_t head;
  volatile size_t tail;
};

struct Input {
  nbt::app::BackGesture back;
  nbt::app::AudioPcm audio;
  nbt::app::MixPrompts prompts;
  nbt::app::CarData car;
  MonoRing ring;
  nbt::mic::Input mic;
  uint64_t now;
  unsigned watch_fkt;
  unsigned seen_fkt;
  unsigned audio_rate;
  int most_fd;
  int mode;
  bool prompts_ok;
  bool car_ok;
  bool ptt_down;
  bool recording;
  bool answer_pending;
  uint64_t ptt_down_ms;
  uint64_t answer_until;
  size_t utterance_count;
  unsigned answer_id;
  /* One prompt per item, spread over time so the mixer's 8 s ring is never
   * overrun. Without a mixer (desktop builds) the gap is zero: the whole
   * report is logged in the same frame, which the tests rely on. */
  bool report_active;
  bool report_no_cap;
  unsigned report_index;
  unsigned report_count;
  uint64_t report_next_ms;
  uint64_t report_show_until;
  unsigned report_items;
};

void ring_write(MonoRing* ring, const int16_t* samples, size_t count) {
  for (size_t i = 0; i < count; ++i) {
    if (ring->head - ring->tail >= kRingSamples) break;
    ring->data[ring->head & kRingMask] = samples[i];
    ++ring->head;
  }
}

int16_t ring_at(const MonoRing* ring, size_t index) { return ring->data[index & kRingMask]; }

/* Decodes the base64 S16LE answer into plain storage; 0 when it will not fit. */
size_t decode_base64(const char* src, uint8_t* out, size_t capacity) {
  size_t written = 0;
  uint32_t acc = 0;
  int bits = 0;
  for (; *src != '\0'; ++src) {
    const char c = *src;
    int value = 0;
    if (c >= 'A' && c <= 'Z') value = c - 'A';
    else if (c >= 'a' && c <= 'z') value = c - 'a' + 26;
    else if (c >= '0' && c <= '9') value = c - '0' + 52;
    else if (c == '+') value = 62;
    else if (c == '/') value = 63;
    else if (c == '=') break;
    else continue;
    acc = (acc << 6) | static_cast<uint32_t>(value);
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      if (written >= capacity) return 0;
      out[written++] = static_cast<uint8_t>((acc >> bits) & 0xffu);
      acc &= (1u << bits) - 1u;
    }
  }
  return written;
}

/* No speech recognition in this milestone. How long the driver spoke selects
 * one of the recorded answers; silence asks them to repeat. */
unsigned choose_answer(const Input* in) {
  const size_t count = in->utterance_count;
  if (count == 0) return 0;
  uint64_t sum_sq = 0;
  size_t voiced = 0;
  for (size_t i = 0; i < count; ++i) {
    const int64_t sample = g_utterance[i];
    sum_sq += static_cast<uint64_t>(sample * sample);
    if (sample > kVoiceThreshold || sample < -kVoiceThreshold) ++voiced;
  }
  const uint64_t mean_sq = sum_sq / count;
  const uint64_t voiced_ms = static_cast<uint64_t>(voiced) * 1000u / kMicRate;
  nbt::app::log_info("VOICE level=%llu voiced_ms=%llu samples=%u",
                     static_cast<unsigned long long>(mean_sq),
                     static_cast<unsigned long long>(voiced_ms),
                     static_cast<unsigned>(count));
  if (mean_sq < 10000ull || voiced_ms < 120u) return 0;  // pardon
  if (voiced_ms < 500u) return 1;                          // ok
  if (voiced_ms < 1300u) return 2;                         // noted
  return 3;                                                // still learning
}

void play_answer(Input* in) {
  const unsigned id = in->answer_id;
  if (id >= voice_ai::kAnswerCount) return;
  const voice_ai::Answer& answer = voice_ai::kAnswers[id];
  const size_t bytes = decode_base64(answer.pcm_b64, g_pcm, sizeof(g_pcm));
  bool played = false;
  if (in->prompts_ok && bytes == answer.pcm_bytes) {
    played = in->prompts.begin(answer.rate, 1) &&
             in->prompts.write(g_pcm, bytes) &&
             in->prompts.end();
    if (!played) in->prompts_ok = false;
  }
  nbt::app::log_info("ANSWER id=%u key=%s label=%s spoken=%s", id, answer.key,
                     answer.label, played ? "yes" : "no");
}

/* --- Read-only car status report -----------------------------------------
 * This is the ID6 analogue of an ID7 assistant's `query_vehicle_status`:
 * a fixed, signed allow-list; a grounded answer built only from values the
 * car actually published; and a spoken number plus an on-screen value. There
 * is no interpretation of the driver's speech and no command is ever sent to
 * the car, so there is nothing to hallucinate and nothing to control. */

void add_clip(ItemClips* item, int id) {
  if (item->count < kMaxItemClips && id >= 0 &&
      static_cast<unsigned>(id) < voice_ai::kClipCount) {
    item->ids[item->count++] = id;
  }
}

/* Pull the number after `"key":` out of iDrive's JSON text. It is deliberately
 * strict: a missing key, a non-numeric value or an implausibly long number is
 * a failure, never a guess. The caller then speaks "no data" instead. */
bool extract_number(const char* value, const char* key, char* out, size_t cap) {
  if (!value || !key || !out || cap < 2) return false;
  char quoted[64];
  if (snprintf(quoted, sizeof(quoted), "\"%s\"", key) < 0) return false;
  const char* found = strstr(value, quoted);
  if (!found) return false;
  const char* at = found + strlen(quoted);
  while (*at == ' ' || *at == '\t') ++at;
  if (*at != ':') return false;
  ++at;
  while (*at == ' ' || *at == '\t') ++at;
  size_t n = 0;
  if (*at == '-' && n + 1 < cap) out[n++] = *at++;
  unsigned digits = 0;
  bool dot = false;
  while (*at && n + 1 < cap) {
    const char c = *at;
    if (c >= '0' && c <= '9') {
      if (digits >= kMaxDigits) return false;
      out[n++] = c;
      ++digits;
    } else if (c == '.' && !dot) {
      out[n++] = c;
      dot = true;
    } else {
      break;
    }
    ++at;
  }
  out[n] = '\0';
  return digits > 0;
}

/* Read each allow-listed property once and turn it into a clip sequence:
 * label, the digits of the number (or "no data"), then the unit. */
void build_report(Input* in) {
  char value[kCdsValueCap] = {0};  /* read() may leave it untouched on failure */
  for (unsigned i = 0; i < kStatusItemCount; ++i) {
    ItemClips* item = &g_items[i];
    item->count = 0;
    const StatusItem& spec = kStatusItems[i];
    uint64_t sequence = 0;
    const bool read_ok = in->car_ok && in->car.read(spec.name, value, sizeof(value), &sequence);
    char number[kNumberCap];
    const bool have = read_ok &&
                      extract_number(value, spec.key, number, sizeof(number));
    g_item_available[i] = have;
    g_item_number[i][0] = '\0';
    if (have) snprintf(g_item_number[i], sizeof(g_item_number[i]), "%s", number);
    add_clip(item, spec.label_clip);
    if (have) {
      for (const char* p = number; *p; ++p) {
        if (*p >= '0' && *p <= '9') add_clip(item, voice_ai::kSN0 + (*p - '0'));
        else if (*p == '.') add_clip(item, voice_ai::kSDot);
        else if (*p == '-') add_clip(item, voice_ai::kSMinus);
      }
      add_clip(item, spec.unit_clip);
    } else {
      add_clip(item, voice_ai::kSNone);
    }
    nbt::app::log_info("CAR-DATA %u/%u name=%s seq=%llu have=%s number=%s value=%s",
                       i + 1, kStatusItemCount, spec.name,
                       static_cast<unsigned long long>(sequence), have ? "yes" : "no",
                       have ? number : "-", read_ok ? value : "-");
  }
  unsigned have_count = 0;
  for (unsigned i = 0; i < kStatusItemCount; ++i) {
    if (g_item_available[i]) ++have_count;
  }
  in->report_items = have_count;
  nbt::app::log_info("CAR-DATA report items=%u/%u", have_count, kStatusItemCount);
}

/* One prompt per item: begin(), each decoded clip written in order, end().
 * All clips are 16 kHz mono, so the mixer concatenates them into one phrase.
 * Returns the phrase's duration in ms, so the caller paces the next item. */
uint64_t speak_item(Input* in, unsigned index) {
  if (index >= kStatusItemCount) return 0;
  const ItemClips& item = g_items[index];
  const StatusItem& spec = kStatusItems[index];
  bool spoken = false;
  uint64_t duration = 0;
  if (in->prompts_ok && item.count) {
    if (in->prompts.begin(kMicRate, 1)) {
      spoken = true;
      for (unsigned j = 0; j < item.count && spoken; ++j) {
        const voice_ai::Clip& clip = voice_ai::kClips[item.ids[j]];
        const size_t bytes = decode_base64(clip.pcm_b64, g_pcm, sizeof(g_pcm));
        spoken = bytes == clip.pcm_bytes && in->prompts.write(g_pcm, bytes);
        duration += clip.pcm_bytes / (2u * kMicRate / 1000u);
      }
      if (spoken) spoken = in->prompts.end();
    }
    if (!spoken) in->prompts_ok = false;
  }
  if (in->report_no_cap) {
    snprintf(g_status_screen, sizeof(g_status_screen), "%s", "NO CAR-DATA CAP");
    nbt::app::log_info("STATUS car-data capability unavailable spoken=%s screen=%s",
                       spoken ? "yes" : "no", g_status_screen);
  } else {
    snprintf(g_status_screen, sizeof(g_status_screen), "%s %s", spec.label,
             g_item_available[index] ? g_item_number[index] : "NO DATA");
    nbt::app::log_info("STATUS %u/%u name=%s value=%s spoken=%s screen=%s", index + 1,
                       kStatusItemCount, spec.name,
                       g_item_available[index] ? g_item_number[index] : "no data",
                       spoken ? "yes" : "no", g_status_screen);
  }
  return spoken ? duration + kReportGapMs : 0;
}

void start_report(Input* in) {
  if (!in->car_ok) {
    ItemClips* only = &g_items[0];
    only->count = 0;
    add_clip(only, voice_ai::kSUnavail);
    for (unsigned i = 1; i < kStatusItemCount; ++i) g_items[i].count = 0;
    g_item_available[0] = false;
    g_item_number[0][0] = '\0';
    in->report_items = 0;
    in->report_no_cap = true;
    in->report_count = 1;
    nbt::app::log_info("CAR-DATA report: capability not granted, no values invented");
    return;
  }
  in->report_no_cap = false;
  in->report_count = kStatusItemCount;
  build_report(in);
}

void on_mic(void* context, const int16_t* samples, size_t count, unsigned rate) {
  Input* in = static_cast<Input*>(context);
  if (rate != kMicRate) return;
  if (in->mode == kAnswer && in->recording) {
    for (size_t i = 0; i < count && in->utterance_count < kUtteranceSamples; ++i) {
      g_utterance[in->utterance_count++] = samples[i];
    }
  } else if (in->mode == kLoopback) {
    ring_write(&in->ring, samples, count);
  }
}

/* The mixer asks for frames at its own rate; resample from the mic's 16 kHz
 * with linear interpolation. Missing samples are silence. */
void render_audio(void* context, int16_t* out_lr, int frames) {
  Input* in = static_cast<Input*>(context);
  if (frames <= 0) return;
  if (in->audio_rate == 0) {
    memset(out_lr, 0, static_cast<size_t>(frames) * 2 * sizeof(int16_t));
    return;
  }
  const size_t available = in->ring.head - in->ring.tail;
  const size_t need =
      static_cast<size_t>(frames) * 16000u / static_cast<size_t>(in->audio_rate);
  if (available < need) {
    memset(out_lr, 0, static_cast<size_t>(frames) * 2 * sizeof(int16_t));
    return;
  }
  for (int i = 0; i < frames; ++i) {
    const size_t whole = static_cast<size_t>(i) * need / static_cast<size_t>(frames);
    const size_t frac_n = (static_cast<size_t>(i) * need) % static_cast<size_t>(frames);
    const int32_t a = ring_at(&in->ring, in->ring.tail + whole);
    const int32_t b = ring_at(&in->ring, in->ring.tail + whole + 1);
    const int32_t value = a + ((b - a) * static_cast<int32_t>(frac_n) / frames);
    out_lr[2 * i] = static_cast<int16_t>(value);
    out_lr[2 * i + 1] = static_cast<int16_t>(value);
  }
  in->ring.tail += need;
}

void on_controller(void* context, const nbt_controller_wire_state& state,
                   const nbt::controller::Event& event) {
  Input* in = static_cast<Input*>(context);
  (void)event;
  in->back.update((state.keys & NBT_CONTROLLER_BACK) != 0, in->now);
}

void apply_settings(const nbt::app::Lifecycle& lifecycle, Input* in) {
  nbt::app::log_set_debug(!strcmp(lifecycle.settings().get("debug_log", "off"), "on"));
  const char* watch = lifecycle.settings().get("watch_fkt", "off");
  in->watch_fkt = !strcmp(watch, "off") ? 0u
                                        : static_cast<unsigned>(strtoul(watch, NULL, 16));
  const char* mode = lifecycle.settings().get("mode", "status");
  if (!strcmp(mode, "answer")) in->mode = kAnswer;
  else if (!strcmp(mode, "loopback")) in->mode = kLoopback;
  else if (!strcmp(mode, "probe")) in->mode = kProbe;
  else in->mode = kStatus;
}

const char* mode_name(int mode) {
  if (mode == kAnswer) return "answer";
  if (mode == kLoopback) return "loopback";
  if (mode == kProbe) return "probe";
  return "status";
}

void log_most(Input* in, const uint8_t* data, size_t length) {
  nbt_most_wire_message message;
  if (nbt_most_wire_decode_message(data, length, &message) != 0) return;
  if (message.fblock != 0x15) return;  // steering wheel buttons
  in->seen_fkt = message.fkt;
  char bytes[96];
  bytes[0] = '\0';
  const size_t show = message.length < 16 ? message.length : 16;
  for (size_t i = 0; i < show; ++i) {
    char pair[4];
    snprintf(pair, sizeof(pair), "%02X", message.data[i]);
    strncat(bytes, pair, sizeof(bytes) - strlen(bytes) - 1);
  }
  const bool watched = in->watch_fkt != 0 && message.fkt == in->watch_fkt;
  nbt::app::log_info("%s KEY inst=%02X fkt=%03X op=%u len=%u data=%s",
                     watched ? "MATCH" : "MOST", message.inst, message.fkt, message.op,
                     static_cast<unsigned>(message.length), bytes);

  if (message.fblock == kMflFblock && message.inst == kMflVoiceInst &&
      message.fkt == kFktVoice && message.op == kMostStatus && message.length >= 1) {
    const uint8_t state = message.data[0];
    if (state == 1) {
      if (!in->ptt_down) {
        in->ptt_down = true;
        in->ptt_down_ms = in->now;
        in->utterance_count = 0;
        in->recording = in->mode == kAnswer;
        nbt::app::log_info("VOICE DOWN");
        if (in->recording) nbt::app::log_info("LISTENING");
      }
    } else if (state == 0 || state == 3) {
      if (in->ptt_down) {
        const uint64_t held = in->now - in->ptt_down_ms;
        in->recording = false;
        if (state == 0) {
          nbt::app::log_info("VOICE UP after %llu ms (%s)",
                             static_cast<unsigned long long>(held),
                             held >= kLongPressMs ? "long" : "short");
          if (held >= kLongPressMs) {
            nbt::app::log_info("VOICE LONG PRESS: AI TRIGGER");
            if (in->mode == kAnswer) {
              in->answer_id = choose_answer(in);
              in->answer_pending = true;
              in->answer_until = in->now + kAnswerShowMs;
            } else if (in->mode == kStatus) {
              start_report(in);
              in->report_active = true;
              in->report_index = 0;
              in->report_next_ms = in->now;
              in->report_show_until = in->now + kReportShowMs;
            }
          }
        } else {
          nbt::app::log_info("VOICE CANCEL after %llu ms",
                             static_cast<unsigned long long>(held));
        }
      }
      in->ptt_down = false;
      in->recording = false;
    }
  }
}

}  // namespace

int main(int argc, char** argv) {
  nbt::app::log_init("voice-ai");
  nbt::app::Lifecycle lifecycle;
  const int started = lifecycle.init(argc, argv);
  if (started != 0) return started;
  nbt::app::log_install_crash_handlers();

  Input in;
  in.ring.head = 0;
  in.ring.tail = 0;
  in.now = 0;
  in.watch_fkt = 0;
  in.seen_fkt = 0;
  in.audio_rate = 0;
  in.most_fd = -1;
  in.mode = kStatus;
  in.prompts_ok = false;
  in.car_ok = false;
  in.ptt_down = false;
  in.recording = false;
  in.answer_pending = false;
  in.ptt_down_ms = 0;
  in.answer_until = 0;
  in.utterance_count = 0;
  in.answer_id = 0;
  in.report_active = false;
  in.report_no_cap = false;
  in.report_index = 0;
  in.report_count = 0;
  in.report_next_ms = 0;
  in.report_show_until = 0;
  in.report_items = 0;
  g_status_screen[0] = '\0';
  apply_settings(lifecycle, &in);

  const bool user = lifecycle.is_user_mode();
  nbt::app::VideoEgl video;
  nbt::frontend::Overlay overlay;
  if (user) {
    const nbt::app::VideoConfig window = {"Voice AI", kPanelWidth, kPanelHeight};
    if (!video.init(lifecycle.surface_id(), &window) || !overlay.init()) {
      nbt::app::log_info("no window: the car will not show it");
      return 1;
    }
  }
  const int width = user ? video.window_width() : kPanelWidth;
  const int height = user ? video.window_height() : kPanelHeight;

  if (user && lifecycle.mic_fd() >= 0) {
    if (!nbt::mic::Input::request(lifecycle.mic_fd(), true)) {
      nbt::app::log_info("microphone request failed");
    }
  }
  if (user) {
    in.audio_rate = 16000;
    if (!in.audio.open(16000, render_audio, &in, true)) {
      nbt::app::log_info("no audio device (desktop builds are expected to say this)");
    } else {
      in.audio_rate = static_cast<unsigned>(in.audio.sample_rate());
    }
  }
  if (user && (in.mode == kAnswer || in.mode == kStatus)) {
    in.prompts_ok = in.prompts.open();
    if (!in.prompts_ok) {
      nbt::app::log_info("no voice prompt mixer: speech on screen and in the log");
    }
  }
  /* car-data is read-only: NBT_CDS_DIR appears only when the capability was
   * granted, and CarData::init() fails cleanly when it was not. */
  in.car_ok = in.car.init();
  const char* most = getenv("NBT_MOST_FD");
  if (user && lifecycle.has_cap("most") && most != NULL) in.most_fd = atoi(most);

  nbt::app::log_info("ready, %dx%d, caps %s, mode %s, car-data %s", width, height,
                     lifecycle.bridge_caps(), mode_name(in.mode),
                     in.car_ok ? "yes" : "no");
  if (!lifecycle.send_ready()) return 1;

  nbt::controller::Input controller;
  uint8_t record[NBT_MOST_WIRE_RECORD_MAX];
  while (!lifecycle.stopping()) {
    const uint64_t now = nbt::app::monotonic_ms();
    in.now = now;
    if (lifecycle.controller_fd() >= 0) {
      controller.poll(lifecycle.controller_fd(), &on_controller, &in);
    }
    if (in.back.poll(now) == nbt::app::BackGesture::kLongHold) {
      nbt::app::log_info("BACK held: closing");
      lifecycle.request_stop();
    }

    struct pollfd fds[2];
    nfds_t used = 0;
    if (in.most_fd >= 0) {
      fds[used].fd = in.most_fd;
      fds[used].events = POLLIN;
      fds[used].revents = 0;
      ++used;
    }
    const int mic_fd = user ? lifecycle.mic_fd() : -1;
    if (mic_fd >= 0) {
      fds[used].fd = mic_fd;
      fds[used].events = POLLIN;
      fds[used].revents = 0;
      ++used;
    }
    if (used > 0 && poll(fds, used, 0) > 0) {
      for (nfds_t i = 0; i < used; ++i) {
        if (!(fds[i].revents & POLLIN)) continue;
        if (fds[i].fd == in.most_fd) {
          const ssize_t got = recv(in.most_fd, record, sizeof(record), 0);
          if (got > 0 &&
              nbt_most_wire_type(record, static_cast<size_t>(got)) == NBT_MOST_WIRE_MESSAGE) {
            log_most(&in, record, static_cast<size_t>(got));
          }
        } else if (fds[i].fd == mic_fd && !in.mic.poll(mic_fd, on_mic, &in)) {
          nbt::app::log_info("microphone link lost: reason=%u", in.mic.reason());
        }
      }
    }

    if (in.answer_pending) {
      in.answer_pending = false;
      play_answer(&in);
    }
    /* One status item per prompt, paced by the phrase the mixer just took.
     * With no mixer the items are emitted on consecutive frames. */
    if (in.report_active && in.now >= in.report_next_ms &&
        in.report_index < in.report_count) {
      const uint64_t duration = speak_item(&in, in.report_index);
      ++in.report_index;
      if (in.report_index >= in.report_count) {
        in.report_active = false;
        in.report_show_until = in.now + kReportShowMs;
        nbt::app::log_info("CAR-DATA report complete items=%u/%u", in.report_items,
                           kStatusItemCount);
      } else {
        in.report_next_ms = in.now + duration;
      }
    }

    nbt::app::HostEvent event;
    while (user && video.poll_event(&event)) {
      const bool escape = event.type == nbt::app::HostEvent::kKeyDown &&
                          event.key == nbt::app::kHostKeyEscape;
      if (escape || event.type == nbt::app::HostEvent::kClose) lifecycle.request_stop();
    }

    bool changed = false;
    char status[24];
    if (in.seen_fkt != 0) {
      snprintf(status, sizeof(status), "KEY %03X", in.seen_fkt);
    } else {
      snprintf(status, sizeof(status), "IDLE");
    }
    lifecycle.tick(now, status, &changed);
    if (changed) apply_settings(lifecycle, &in);
    (void)lifecycle.consume_show_requested();

    if (user) {
      glViewport(0, 0, width, height);
      glClearColor(0.05f, 0.07f, 0.09f, 1.0f);
      glClear(GL_COLOR_BUFFER_BIT);
      const int scale = nbt::frontend::Overlay::scale_for(height) * 2;
      overlay.begin(width, height);
      char label[64];
      if (in.recording) {
        snprintf(label, sizeof(label), "%s", "LISTENING...");
      } else if (in.report_active || in.now < in.report_show_until) {
        snprintf(label, sizeof(label), "%s", g_status_screen);
      } else if (in.now < in.answer_until) {
        snprintf(label, sizeof(label), "%s", voice_ai::kAnswers[in.answer_id].label);
      } else {
        snprintf(label, sizeof(label), "last FKT %03X", in.seen_fkt);
      }
      overlay.text((width - nbt::frontend::Overlay::text_width(label, scale)) / 2,
                   (height - nbt::frontend::Overlay::kGlyph * scale) / 2, scale, label,
                   0xffffffffu);
      overlay.end();
      video.swap();
    }
    const uint64_t spent = nbt::app::monotonic_ms() - now;
    usleep(static_cast<useconds_t>((spent < kFrameMs ? kFrameMs - spent : 1) * 1000));
  }

  if (user && lifecycle.mic_fd() >= 0) nbt::mic::Input::request(lifecycle.mic_fd(), false);
  in.prompts.close();
  in.audio.close();
  overlay.shutdown();
  video.shutdown();
  lifecycle.close_fds();
  return 0;
}
