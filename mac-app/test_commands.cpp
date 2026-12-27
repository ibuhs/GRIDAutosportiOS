// Engine commands for the macOS build only; the iOS app does not contain them.
//
// "cmd ai" in the input script (input_script.cpp) hands the player's car to the game's own drivers, as the
// game does itself once the player has finished a race. A script can then play whole races, which records
// the shaders of a track without anyone at the controls. The request waits until a race runs and is carried
// out when the game reads the controller, on the game's own thread. Once per race: asking again builds a new
// driver while the game's worker threads may still use the old one (GRID 2 crashed that way).
//
// Addresses belong to default.xex 0.0.0.3 (title 434D0851, media 0F170E8E).

#include "gridautosport_pch.h"

#include <atomic>
#include <cstdio>
#include <string>

REX_EXTERN(__imp__sub_8305ED90);   // reads the controllers, every frame
REX_EXTERN(__imp__sub_82E40790);  // the update every state of the game's flow graph goes through
REX_EXTERN(sub_822EE4A8);           // hands the cars of all local players to the AI

namespace {
std::atomic<bool> g_ai{false};
std::atomic<uint32_t> g_services{0};  // the context the states find the game's managers in
}  // namespace

REX_HOOK_RAW(sub_82E40790) {
  if (const uint32_t context = REX_LOAD_U32(ctx.r3.u32 + 12)) g_services = context;
  __imp__sub_82E40790(ctx, base);
}

REX_HOOK_RAW(sub_8305ED90) {
  __imp__sub_8305ED90(ctx, base);
  static uint32_t polls = 0;
  if (++polls % 30 != 0 || !g_ai || !g_services) return;
  // The body of StateAiControl (sub_82550D20), the state the game's own flow uses for this.
  const uint32_t race = REX_LOAD_U32(REX_LOAD_U32(g_services + 4) + REX_LOAD_U32(0x83386B60) * 4);
  const uint32_t managers = race ? REX_LOAD_U32(race + 4) : 0;
  if (!managers) return;
  const uint32_t controls = REX_LOAD_U32(managers + REX_LOAD_U32(0x83395998) * 4);
  const uint32_t cars = REX_LOAD_U32(managers + REX_LOAD_U32(0x833959E4) * 4);
  if (!controls || !cars || REX_LOAD_U32(controls + 444) != 2) return;  // 2: a player drives
  REX_STORE_U32(controls + 444, 0);
  const PPCContext saved = ctx;
  ctx.r1.u32 -= 0x200;
  ctx.r3.u64 = cars;
  sub_822EE4A8(ctx, base);
  ctx = saved;
  g_ai = false;
  printf("command: ai: the game drives\n");
}

void RunEngineCommand(const std::string& text) {
  if (text == "ai") {
    g_ai = true;
  } else {
    printf("command: unknown: %s\n", text.c_str());
  }
}
