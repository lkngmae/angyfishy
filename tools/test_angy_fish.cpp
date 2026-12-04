// Host-side tests for angy_fish.h (no ESP32 needed).
//   g++ -std=c++17 -Wall -Wextra -I. tools/test_angy_fish.cpp -o /tmp/test_angy_fish && /tmp/test_angy_fish
#include <cstdio>
#include <cstdlib>
#include <random>
#include <vector>

#include "angy_fish.h"
#include "phrases.h"

using namespace angy_fish;

static int failures = 0;
#define CHECK(cond, msg)                                   \
  do {                                                     \
    if (!(cond)) { std::printf("FAIL: %s\n", msg); failures++; } \
    else { std::printf("ok:   %s\n", msg); }               \
  } while (0)

static std::mt19937 rng(42);

// 256-sample (16 ms) block of white noise with the given RMS (0..1) and DC offset.
static std::vector<uint8_t> block(float rms, int dc = 0) {
  std::vector<int16_t> s(256);
  std::normal_distribution<float> n(0.0f, rms * 32768.0f);
  for (auto &v : s) v = static_cast<int16_t>(std::max(-32768.0f, std::min(32767.0f, n(rng) + dc)));
  std::vector<uint8_t> b(s.size() * 2);
  std::memcpy(b.data(), s.data(), b.size());
  return b;
}

// Feed `ms` of audio at `rms`; returns the time (ms into the segment) of the first trigger, or -1.
static int run(LoudnessDetector &d, float rms, int ms, bool armed = true, int dc = 0) {
  int first = -1, t = 0;
  for (int i = 0; i < ms / 16; i++, t += 16) {
    auto b = block(rms, dc);
    if (d.feed(b.data(), b.size(), armed) && first < 0) first = t;
  }
  return first;
}

int main() {
  {
    LoudnessDetector d;
    CHECK(run(d, 0.002f, 20000) == -1, "steady quiet room never triggers");
    int t = run(d, 0.02f, 1000);  // 10x louder (+20 dB)
    CHECK(t >= 0, "sudden 10x louder triggers");
    CHECK(t >= 100 && t <= 600, "...and not instantly (hold) but within ~0.6 s");
    CHECK(d.trigger_rms() > d.baseline() * 2.0f, "reported level is well above baseline");
  }
  {
    LoudnessDetector d;
    run(d, 0.00005f, 10000);  // near-digital-silence room
    CHECK(run(d, 0.003f, 2000) == -1, "big ratio but below absolute floor does not trigger");
  }
  {
    LoudnessDetector d;
    run(d, 0.01f, 10000);
    CHECK(run(d, 0.05f, 2000, /*armed=*/false) == -1, "never triggers while disarmed (fish talking)");
    CHECK(run(d, 0.01f, 500) == -1, "no instant re-trigger when re-armed in an unchanged room");
  }
  {
    LoudnessDetector d;
    run(d, 0.01f, 10000);
    CHECK(run(d, 0.03f, 48) == -1, "a <120 ms spike (clap/pop) is ignored");
  }
  {
    LoudnessDetector d;
    CHECK(run(d, 0.002f, 5000, true, 12000) == -1, "large DC offset alone is not 'loud'");
  }
  {
    LoudnessDetector d;
    bool fired = false;
    float level = 0.005f;
    for (int sec = 0; sec < 120; sec++) {  // ambient creeps up 0.005 -> ~0.02 over 2 min
      level *= 1.0117f;
      fired |= run(d, level, 1000) >= 0;
    }
    CHECK(!fired, "slow ambient drift (party gradually getting busy) does not trigger");
  }
  {
    LoudnessDetector d;
    run(d, 0.01f, 10000);
    int fires = 0;
    for (int i = 0; i < 200; i++) { auto b = block(0.1f); fires += d.feed(b.data(), b.size(), true); }
    CHECK(fires >= 1, "sustained shouting keeps triggering when armed (caller rate-limits)");
  }

  // ---- phrase bank & player ----
  CHECK(PHRASE_COUNT >= 5, "phrase bank has several phrases");
  bool sane = true, has[3] = {false, false, false};
  for (size_t i = 0; i < PHRASE_COUNT; i++) {
    sane &= PHRASES[i].samples > 1000 && PHRASES[i].pcm != nullptr && PHRASES[i].text[0] != 0;
    has[0] |= std::strcmp(PHRASES[i].text, "Shut up!") == 0;
    has[1] |= std::strcmp(PHRASES[i].text, "Quiet in here!") == 0;
    has[2] |= std::strcmp(PHRASES[i].text, "Stop talking!") == 0;
  }
  CHECK(sane, "every phrase has text and audio");
  CHECK(has[0] && has[1] && has[2], "bank contains 'Shut up!', 'Quiet in here!', 'Stop talking!'");

  {
    size_t last = static_cast<size_t>(-1);
    bool repeat = false;
    std::vector<int> seen(PHRASE_COUNT, 0);
    for (uint32_t r = 0; r < 5000; r++) {
      size_t idx = player.pick(rng());
      repeat |= (idx == last);
      last = idx;
      seen[idx]++;
    }
    CHECK(!repeat, "never picks the same phrase twice in a row");
    bool all = true;
    for (int c : seen) all &= c > 0;
    CHECK(all, "every phrase gets picked eventually");
  }
  {
    // Stream a phrase through a speaker that only accepts a few hundred bytes at a time.
    for (size_t idx = 0; idx < PHRASE_COUNT; idx++) {
      player.start(idx);
      std::vector<uint8_t> out;
      int guard = 0;
      while (player.active() && guard++ < 1000000) {
        size_t len = 0;
        const uint8_t *c = player.next_chunk(1024, &len);
        if (len > 0) {
          size_t accepted = (guard % 3 == 0) ? 0 : std::min<size_t>(len, 300 + (guard % 5) * 2);  // partial / zero writes
          out.insert(out.end(), c, c + accepted);
          player.advance(accepted);
        } else {
          player.finish();
        }
      }
      const uint8_t *src = reinterpret_cast<const uint8_t *>(PHRASES[idx].pcm);
      bool same = out.size() == PHRASES[idx].samples * 2u && std::memcmp(out.data(), src, out.size()) == 0;
      if (!same) { CHECK(false, "streamed audio identical to source"); break; }
      if (idx == PHRASE_COUNT - 1) CHECK(true, "all phrases stream out byte-identical despite partial writes");
    }
    CHECK(!player.active(), "player inactive after finish");
  }

  std::printf("\n%s (%d failure%s)\n", failures ? "TESTS FAILED" : "ALL TESTS PASSED", failures, failures == 1 ? "" : "s");
  return failures ? 1 : 0;
}
