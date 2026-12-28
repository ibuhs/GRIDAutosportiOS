// GRID Autosport, default.xex 0.0.0.3 (title 434D0851, media 0F170E8E). Hooks into the translated
// code; every address belongs to that executable.

#include "gridautosport_pch.h"

#include <pthread.h>
#include <sched.h>
#include <time.h>

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

#include <rex/logging/log_category.h>

#include "renderer_options.h"

using Clock = std::chrono::steady_clock;

static void SleepMicroseconds(long microseconds) {
  const timespec pause = {0, microseconds * 1000};
  nanosleep(&pause, nullptr);
}

// Direct3D's waits for the GPU (ring buffer space, fences, resources) call this check in a loop.
// Its pause of 32 db16cyc instructions, about 2,000 cycles on the console, translates to nothing,
// so a waiting thread would spin a whole core. A check that says "keep waiting" (1) yields for the
// first millisecond of a wait and then sleeps 0.1 ms. r3 is the wait record; checks more than 2 ms
// apart belong to different waits.
REX_EXTERN(__imp__sub_827E42E8);
REX_HOOK_RAW(sub_827E42E8) {
  thread_local u32 wait_record = 0;
  thread_local Clock::time_point wait_started;
  thread_local Clock::time_point last_check;
  const u32 record = ctx.r3.u32;
  __imp__sub_827E42E8(ctx, base);
  if (ctx.r3.u32 == 0) {
    wait_record = 0;
    return;
  }
  const auto now = Clock::now();
  if (record != wait_record || now - last_check > std::chrono::milliseconds(2)) {
    wait_record = record;
    wait_started = now;
  }
  if (now - wait_started < std::chrono::milliseconds(1)) {
    sched_yield();
  } else {
    SleepMicroseconds(100);
  }
  last_check = Clock::now();
}

// Thread names. The game names its threads from outside (the SetThreadName exception through
// RaiseException, sub_827C9F88). In the runtime a new thread stores its own first name before it
// enters guest code; when both happen at the same moment, the same string is freed twice and the
// app aborts. Names only serve debuggers, so one that arrives before the thread has reached its
// XAPI entry (sub_827D1C30) is dropped.
namespace {
std::mutex g_thread_lock;
std::unordered_set<u32> g_started_threads;
}  // namespace

// Both hosts call this at each start: thread IDs of an earlier start in the same process say nothing.
void gridautosport::ResetGameFixes() {
  std::lock_guard guard(g_thread_lock);
  g_started_threads.clear();
}

REX_EXTERN(__imp__sub_827D1C30);
REX_HOOK_RAW(sub_827D1C30) {
  const u32 thread = REX_LOAD_U32(ctx.r13.u32 + 256);
  {
    std::lock_guard guard(g_thread_lock);
    g_started_threads.insert(REX_LOAD_U32(thread + 332));
  }
  __imp__sub_827D1C30(ctx, base);
}

REX_EXTERN(__imp__sub_827C9F88);
REX_HOOK_RAW(sub_827C9F88) {
  constexpr u32 kSetThreadName = 0x406D1388;
  if (ctx.r3.u32 == kSetThreadName && ctx.r6.u32 != 0 && REX_LOAD_U32(ctx.r6.u32) == 0x1000) {
    const u32 target = REX_LOAD_U32(ctx.r6.u32 + 8);
    if (target != ~u32{0}) {
      std::lock_guard guard(g_thread_lock);
      if (!g_started_threads.contains(target)) {
        return;
      }
    }
  }
  __imp__sub_827C9F88(ctx, base);
}

// XContentCreateEx (user, drive name, content, flags, ...; the overlapped is on the caller's
// stack). With an overlapped the runtime opens the package after this has returned and reads the
// drive name only then, but the name may be in the caller's stack frame. So the call comes back
// when the package is open.
REX_EXTERN(__imp__sub_827C3B10);
REX_HOOK_RAW(sub_827C3B10) {
  constexpr u32 kPending = 997;
  const u32 overlapped = REX_LOAD_U32(ctx.r1.u32 + 84);
  __imp__sub_827C3B10(ctx, base);
  if (ctx.r3.u32 != kPending || overlapped == 0) {
    return;
  }
  const auto start = Clock::now();
  while (REX_LOAD_U32(overlapped) == kPending) {
    if (Clock::now() - start > std::chrono::seconds(60)) {
      REXLOG_WARN("XContentCreate did not finish in 60 s");
      break;
    }
    SleepMicroseconds(1000);
  }
}

// The disc check. The game asks the system to verify its files on the disc (XamMediaVerification*,
// looked up by number in xam.xex). The runtime has the names but no code behind them, so their
// answers were leftovers in a register, and half a minute after the title the game reported a bad
// disc and ended itself. A console whose system lacks these functions is a case the game knows: its
// wrappers then answer as below, and nothing is checked. The hash check on import covers the image.
REX_HOOK_RAW(sub_827C6388) {  // XamMediaVerificationCreate
  ctx.r3.u64 = 0;
}

REX_HOOK_RAW(sub_827C6410) {}  // XamMediaVerificationClose

REX_HOOK_RAW(sub_827C6460) {  // XamMediaVerificationVerify
  ctx.r3.u64 = 0;
}

REX_HOOK_RAW(sub_827C64F0) {  // XamMediaVerificationFailedBlocks: none failed, the check is over
  if (const u32 result = ctx.r3.u32; result != 0) {
    for (u32 offset = 0; offset < 24; offset += 4) {
      REX_STORE_U32(result + offset, 0);
    }
    REX_STORE_U32(result + 20, 1);
  }
  ctx.r3.u64 = 0;
}

// Sounds that never end. The game's audio engine (Wwise) ends a sound once it has received as many
// samples as the sound's header names: 512 for each XMA frame. The runtime's decoder holds back the
// last 320 samples of a frame until the next frame arrives, so every sound comes out one frame
// short, and when its data is used up the missing frame never comes. The engine then waits for
// good. Found in The Amazing Spider-Man, whose first loading screen waits for a narrator; this game
// has the same Wwise code, so the fix was in place before its first run.
//
// A source (bank sounds: sub_831361A0, streamed sounds: sub_831373F8) holds its total samples at
// +20, the samples received at +24 and the loops left, with this one, at +56. Its XMAPlayback
// object is at +60 (bank) or +92 (streamed). While that object is locked, its first stream holds a
// copy of the decoder's context at +0 and the address of the output ring at +68.
namespace {

constexpr uint32_t kFrameSamples = 512;
constexpr uint32_t kBlockBytes = 256;

struct Stall {
  uint32_t received;
  uint32_t polls;
};

// Adds the frame the decoder kept, as silence, when a source has used up its data and is short.
// more_data: whether a streamed source still has data to hand to the decoder.
void AddHeldFrame(uint8_t* base, uint32_t source, uint32_t playback, bool more_data) {
  const uint32_t total = REX_LOAD_U32(source + 20);
  const uint32_t received = REX_LOAD_U32(source + 24);
  if (REX_LOAD_U16(source + 56) != 1 || received >= total) {
    return;
  }
  const uint32_t stream = REX_LOAD_U32(playback + 8);
  const uint32_t word0 = REX_LOAD_U32(stream);
  const uint32_t word1 = REX_LOAD_U32(stream + 4);
  const uint32_t read = REX_LOAD_U32(stream + 36) & 31;
  uint32_t write = word0 >> 27;
  const bool has_input = (word0 >> 20 & 3) != 0;
  const bool ring_empty = read == write && (word1 >> 31) != 0;
  if (has_input || !ring_empty) {
    return;
  }

  // One frame short is the decoder's normal ending. A larger gap (a frame the decoder rejected)
  // is filled only after the sound has stood still for a while. Only the audio thread comes here.
  const uint32_t missing = total - received;
  if (missing > kFrameSamples) {
    static std::unordered_map<uint32_t, Stall> stalls;
    Stall& stall = stalls[source];
    if (stall.received != received) {
      stall = {received, 0};
    }
    if (more_data || ++stall.polls < 16) {
      return;
    }
    static uint32_t reported = 0;
    if (reported++ < 20) {
      REXLOG_WARN(
          "Sound {:08X} stopped {} samples before its end; filled with silence ({} received, "
          "context {:08X} {:08X} {:08X} {:08X} {:08X} {:08X})",
          source, missing, received, word0, word1, REX_LOAD_U32(stream + 8),
          REX_LOAD_U32(stream + 12), REX_LOAD_U32(stream + 16), REX_LOAD_U32(stream + 20));
    }
  }

  const uint32_t blocks = word0 >> 22 & 31;
  const uint32_t frame_blocks = 4u << (word1 >> 29 & 1);
  if (blocks <= frame_blocks) {
    return;
  }
  const uint32_t ring = REX_LOAD_U32(stream + 68);
  for (uint32_t i = 0; i < frame_blocks; ++i) {
    for (uint32_t byte = 0; byte < kBlockBytes; byte += 4) {
      REX_STORE_U32(ring + write * kBlockBytes + byte, 0);
    }
    write = (write + 1) % blocks;
  }
  REX_STORE_U32(stream, (word0 & 0x07FFFFFF) | write << 27);
}

thread_local uint32_t g_streamed_source = 0;

}  // namespace

// The threads the sound passes through, marked for the scheduler. The mixer, the output callback and the game's
// audio engine each wait for one another, so none looks busy, and the runtime starts them without a scheduling
// class. Once the phone is warm iOS runs such threads late or on its slow cores and sounds drop out.
// GRIDAUTOSPORT_SOUND_THREADS=0 leaves them as they were.
namespace {

void MarkSoundThread(const char* what) {
  thread_local bool marked = false;
  if (marked) {
    return;
  }
  marked = true;
  // GRIDAUTOSPORT_SOUND_THREADS, for tests: 0 leaves the threads alone, slow gives them the least a
  // thread can have, engine does that to the game's audio engine only.
  const char* setting = std::getenv("GRIDAUTOSPORT_SOUND_THREADS");
  char test = setting ? setting[0] : '\0';
  if (test == 'e') test = what[0] == 'a' ? 's' : '0';
  const int result =
      test == '0' ? 0 : pthread_set_qos_class_self_np(test == 's' ? QOS_CLASS_BACKGROUND : QOS_CLASS_USER_INTERACTIVE, 0);
  REXLOG_INFO("Sound thread '{}': {}", what,
              result ? std::strerror(result) : test == '0' ? "left as it was" : test == 's' ? "slowed" : "marked user-interactive");
}

// Counts, for the log, how often a playing sound had nothing ready when its turn came: each time is a gap that can
// be heard. "decoder": its data was there but not decoded yet; "disc": the data itself had not arrived.
// Only the audio engine's thread comes here.
void CountSound(bool ready, bool dry, bool has_input) {
  static uint32_t served = 0, decoder_late = 0, disc_late = 0;
  static Clock::time_point since = Clock::now();
  served += ready;
  if (dry) {
    ++(has_input ? decoder_late : disc_late);
  }
  const auto now = Clock::now();
  if (now - since >= std::chrono::seconds(10)) {
    if (decoder_late || disc_late) {
      REXLOG_INFO("Sound: {} blocks played, {} gaps (decoder late {}, disc late {}) in {:.1f} s", served,
                  decoder_late + disc_late, decoder_late, disc_late, std::chrono::duration<double>(now - since).count());
    }
    served = decoder_late = disc_late = 0;
    since = now;
  }
}

// Counts, for the log, short silences between sound in what goes to the speaker (periods of 5.33 ms). XAudio2's mixer
// runs on without the game's audio engine: when that is late, the mixer has nothing to play and sends silence.
void CountOutput(uint8_t* base, uint32_t samples) {
  static uint32_t silent = 0, cuts = 0, cut_periods = 0;
  static bool heard = false;
  static Clock::time_point since = Clock::now();
  uint32_t any = 0;
  for (uint32_t i = 0; i < 6 * 256 * 4; i += 4) {
    any |= REX_LOAD_U32(samples + i) & 0x7FFFFFFF;
  }
  if (any == 0) {
    ++silent;
  } else {
    if (heard && silent != 0 && silent <= 60) {
      ++cuts;
      cut_periods += silent;
    }
    silent = 0;
    heard = true;
  }
  const auto now = Clock::now();
  if (now - since >= std::chrono::seconds(10)) {
    if (cuts) REXLOG_INFO("Sound: cut out {} times, {:.0f} ms in all, in the last 10 s", cuts, cut_periods * 5.333);
    cuts = cut_periods = 0;
    since = now;
  }
}

// Whether the decoder still has data of this sound to work on.
bool HasInput(uint8_t* base, uint32_t playback) {
  return (REX_LOAD_U32(REX_LOAD_U32(playback + 8)) >> 20 & 3) != 0;
}

constexpr uint32_t kDataReady = 45, kNoDataReady = 46;  // the audio engine's own results

}  // namespace

// Bank sounds: counts the samples that are ready, called with the decoder locked.
REX_EXTERN(__imp__sub_831361A0);
REX_HOOK_RAW(sub_831361A0) {
  const uint32_t source = ctx.r3.u32;
  MarkSoundThread("audio engine");
  AddHeldFrame(base, source, REX_LOAD_U32(source + 60), false);
  __imp__sub_831361A0(ctx, base);
  const uint32_t result = ctx.r3.u32;
  CountSound(result == kDataReady, result == kNoDataReady && REX_LOAD_U32(source + 24) != 0,
             HasInput(base, REX_LOAD_U32(source + 60)));
}

// Streamed sounds: sub_831373F8 locks the decoder and then takes samples with
// XMAPlaybackConsumeDecodedData (sub_831D41B8) directly.
REX_EXTERN(__imp__sub_831373F8);
REX_HOOK_RAW(sub_831373F8) {
  const uint32_t source = ctx.r3.u32;
  const uint32_t buffer = ctx.r4.u32;
  MarkSoundThread("audio engine");
  g_streamed_source = source;
  __imp__sub_831373F8(ctx, base);
  g_streamed_source = 0;
  const uint32_t result = REX_LOAD_U32(buffer + 40);
  CountSound(result == kDataReady, result == kNoDataReady && REX_LOAD_U32(source + 24) != 0,
             HasInput(base, REX_LOAD_U32(source + 92)));
}

REX_EXTERN(__imp__sub_831D41B8);
REX_HOOK_RAW(sub_831D41B8) {
  if (const uint32_t source = g_streamed_source; source != 0) {
    g_streamed_source = 0;
    const uint32_t playback = ctx.r3.u32;
    if (playback == REX_LOAD_U32(source + 92)) {
      // Bit 7 of +90: the whole file has been read.
      const bool more_data = (REX_LOAD_U8(source + 90) & 0x80) == 0;
      AddHeldFrame(base, source, playback, more_data);
    }
  }
  __imp__sub_831D41B8(ctx, base);
}

// XAudio2's mixing thread.
REX_EXTERN(__imp__sub_831AC1F8);
REX_HOOK_RAW(sub_831AC1F8) {
  MarkSoundThread("mixer");
  __imp__sub_831AC1F8(ctx, base);
}

// XAudio2's output callback, on the runtime's audio thread.
REX_EXTERN(__imp__sub_831AFDF0);
REX_HOOK_RAW(sub_831AFDF0) {
  MarkSoundThread("output");
  CountOutput(base, REX_LOAD_U32(ctx.r3.u32 + 60));
  __imp__sub_831AFDF0(ctx, base);
}

// The system's sign-in screen, which the game opens after "You're not connected". It waits until the system
// has reported a screen that opened and closed again; the runtime has no such screen and reports only that
// one was closed, so the wait would never end (seen in GRID 2, which has the same code: it stayed on its
// logo for good). Answer that the screen could not be opened.
REX_HOOK_RAW(sub_82C75788) {
  ctx.r3.u64 = 0;  // was it opened?
}
