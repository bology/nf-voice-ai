// SPDX-License-Identifier: MPL-2.0
/* Voice AI for NBT Manager. It watches the steering wheel's voice button
 * (MOST FBlock 15), records while the button is held and answers with one of
 * a few spoken Chinese phrases, played through the manager's voice prompts.
 * There is no ASR yet: the answer is chosen from how much was said, so the
 * whole round trip works offline. The earlier probe modes (mic loopback and
 * raw MOST logging) remain as settings. Nothing runs before main(); C++11,
 * no exceptions, no RTTI. */
#include <poll.h>
#include <sys/socket.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <GLES2/gl2.h>

#include "answers.h"
#include "nbt/app/audio_mix.hpp"
#include "nbt/app/audio_pcm.hpp"
#include "nbt/app/back_gesture.hpp"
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

enum Mode { kAnswer = 0, kLoopback = 1, kProbe = 2 };

/* Plain storage, no constructors: too large for the head unit's stack. */
int16_t g_utterance[kUtteranceSamples];
uint8_t g_pcm[voice_ai::kMaxAnswerPcmBytes];

struct MonoRing {
  int16_t data[kRingSamples];
  volatile size_t head;
  volatile size_t tail;
};

struct Input {
  nbt::app::BackGesture back;
  nbt::app::AudioPcm audio;
  nbt::app::MixPrompts prompts;
  MonoRing ring;
  nbt::mic::Input mic;
  uint64_t now;
  unsigned watch_fkt;
  unsigned seen_fkt;
  unsigned audio_rate;
  int most_fd;
  int mode;
  bool prompts_ok;
  bool ptt_down;
  bool recording;
  bool answer_pending;
  uint64_t ptt_down_ms;
  uint64_t answer_until;
  size_t utterance_count;
  unsigned answer_id;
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
  const char* mode = lifecycle.settings().get("mode", "answer");
  if (!strcmp(mode, "loopback")) in->mode = kLoopback;
  else if (!strcmp(mode, "probe")) in->mode = kProbe;
  else in->mode = kAnswer;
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
  in.mode = kAnswer;
  in.prompts_ok = false;
  in.ptt_down = false;
  in.recording = false;
  in.answer_pending = false;
  in.ptt_down_ms = 0;
  in.answer_until = 0;
  in.utterance_count = 0;
  in.answer_id = 0;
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
  if (user && in.mode == kAnswer) {
    in.prompts_ok = in.prompts.open();
    if (!in.prompts_ok) {
      nbt::app::log_info("no voice prompt mixer: answers on screen and in the log");
    }
  }
  const char* most = getenv("NBT_MOST_FD");
  if (user && lifecycle.has_cap("most") && most != NULL) in.most_fd = atoi(most);

  nbt::app::log_info("ready, %dx%d, caps %s, mode %s", width, height,
                     lifecycle.bridge_caps(),
                     in.mode == kAnswer ? "answer" : (in.mode == kLoopback ? "loopback" : "probe"));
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
