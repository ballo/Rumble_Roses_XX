// Rumble_Roses_XX - ReXGlue Recompiled Project

#include <atomic>

#include "generated/default/Rumble_Roses_XX_funcs.h"

// ============================================================================
// Crash diagnostics + coroutine resume emulation for the engine's hand-
// written context-switching primitives.
//
// The engine implements async tasks as saved continuations:
//   sub_824726C0(block)  "suspend": saves f14-f31, r13, r16-r31, CR,
//                        lr=[block+308], r1=[block+144] into the block and
//                        returns 0 normally.
//   sub_82472470(block, value)  "resume": restores all of that from the
//                        block and ends in blr to the restored lr - a JUMP
//                        to a mid-function address, abandoning the current
//                        call chain. ([block+312] != 0 selects an RtlUnwind
//                        path instead; RtlUnwind is a stub in ReX 0.13.1.)
//
// ReXGlue codegen lowers every trailing blr to a host C++ return, so the
// resume cannot work as-is:
//   - running the body clobbers r1/r16-r31 for the (still live) caller
//     chain  -> observed as r31=0 and SIGBUS reading guest 0x1A4 in
//     sub_822FD9F8's `lwz r11,420(r31)`;
//   - some callers end with the call as their last instruction and no
//     epilogue (the hardware never returns), so even a clean "return"
//     leaves r1 shifted.
//
// Emulation strategy:
//   - Resume into sub_822E7FD0 (the async task body) with a non-zero value
//     is the task-completion case. We run the resume body (which restores
//     the full guest state from the block into ctx) and then throw
//     ContinueCoroutine. The exception abandons the dead host chain and is
//     caught by sub_822E7FD0's own hook - exactly where the hardware would
//     have "returned" - which runs the continuation's tail and returns, so
//     sub_822EAC18 continues with the state the hardware would have given.
//   - Any other resume target falls back to skipping the body (Path A has
//     no memory side effects) plus an epilogue repair for the known
//     no-epilogue callers, and is logged loudly.
// ============================================================================

namespace {

// Thrown by the resume hook after guest state has been restored from the
// context block; caught by the hook of the function that owns the resume
// target. Thrown and caught inside this translation unit only.
struct ContinueCoroutine {};

constexpr int kMaxLogs = 64;

template <typename... Args>
bool ShouldLog(std::atomic<int>& counter) {
  return counter.fetch_add(1, std::memory_order_relaxed) < kMaxLogs;
}

// Reads a big-endian guest stack slot the way REX_STACK_LOAD_U64 does.
u64 LoadGuestStack(u8* base, u32 guest_addr) {
  return __builtin_bswap64(
      *reinterpret_cast<volatile u64*>(base + static_cast<u32>(guest_addr)));
}

// Guest address range of sub_822E7FD0 (the async task body whose suspend
// point 0x822E8024 this fix targets).
constexpr u32 kTaskBodyStart = 0x822E7FD0;
constexpr u32 kTaskBodyEnd = 0x822E82B0;

}  // namespace

REX_HOOK_RAW(sub_82472470) {
  static std::atomic<int> counter{};
  const u32 block = ctx.r3.u32;
  // Deterministic: [r3+312] is only read by the callee, never written here.
  const bool resumes_context = REX_LOAD_U32(block + 312) == 0;
  if (ShouldLog(counter)) {
    REXCPU_INFO("sub_82472470 #{:08x} entry: caller_lr={:08x} r4={:08x} r5={:08x} r6={:08x} "
                "block={:08x} [b+144]={:08x} [b+308]={:08x} [b+312]={:08x} resume={}",
                counter.load(std::memory_order_relaxed), static_cast<u32>(ctx.lr), ctx.r4.u32,
                ctx.r5.u32, ctx.r6.u32, block, REX_LOAD_U64(block + 144),
                REX_LOAD_U32(block + 308), REX_LOAD_U32(block + 312), resumes_context);
  }
  if (resumes_context) {
    const u32 resume_pc = REX_LOAD_U32(block + 308);
    const u32 resume_value = ctx.r6.u32;  // the body's final "mr r3,r6"
    if (resume_pc >= kTaskBodyStart && resume_pc < kTaskBodyEnd && resume_value != 0) {
      // Faithful resume: restore the full guest state from the block, then
      // abandon the dead host chain via exception; sub_822E7FD0's hook
      // catches it and finishes the continuation.
      REXCPU_INFO("sub_82472470 faithful-resume: block={:08x} pc={:08x} r1={:08x} value={:08x}",
                  block, resume_pc, REX_LOAD_U64(block + 144), resume_value);
      __imp__sub_82472470(ctx, base);
      throw ContinueCoroutine{};
    }
    // Fallback: skip the body (Path A is a pure register reload + jump with
    // no memory side effects) and let the caller chain unwind. Repair the
    // frames of callers that end with this call and no epilogue (on
    // hardware the switch never returns, so they never pop):
    //   0x822E5354 -> sub_822E5320  (stw r12,-8; std r31,-16; stwu r1,-96)
    //   0x822FB26C -> sub_822FB238  (same pattern)
    // Saved slots relative to the current (unpopped) r1: r31 @ [r1+80],
    // r12 @ [r1+88].
    const u32 caller_ret = static_cast<u32>(ctx.lr);
    REXCPU_WARN("sub_82472470 skip-resume (fallback): block={:08x} pc={:08x} "
                "caller_lr={:08x}",
                block, resume_pc, caller_ret);
    if (caller_ret == 0x822E5354 || caller_ret == 0x822FB26C) {
      ctx.r31.u64 = REX_STACK_LOAD_U64(ctx.r1.u32 + 80);
      ctx.r12.u64 = REX_STACK_LOAD_U32(ctx.r1.u32 + 88);
      ctx.lr = ctx.r12.u64;
      ctx.r1.u32 += 96;
    }
    ctx.r3.u64 = ctx.r6.u64;
    return;
  }
  __imp__sub_82472470(ctx, base);
}

REX_HOOK_RAW(sub_822E7FD0) {
  try {
    __imp__sub_822E7FD0(ctx, base);
  } catch (const ContinueCoroutine&) {
    // A resume targeted this function: ctx now holds the state restored
    // from the context block (r1 = this function's frame at suspend time,
    // r16-r31/r13/f14-f31/CR as saved). Run the continuation's tail for
    // the non-zero-value case, derived from the generated code:
    //   loc_822E80FC: r31 = 0x80004005
    //   loc_822E8298: r3 = r1+96; bl sub_822FB648; r3 = r31
    //   epilogue:     r1 += 1088; __restgprlr_28 (pops this function's
    //                 frame, restoring the caller's r28-r31 and lr)
    REXCPU_INFO("sub_822E7FD0 continuation completed: r1={:08x}", ctx.r1.u32);
    ctx.r31.u64 = 0x80004005;
    ctx.r3.u64 = ctx.r1.u32 + 96;
    sub_822FB648(ctx, base);
    ctx.r3.u64 = 0x80004005;
    ctx.r1.u32 += 1088;
    __restgprlr_28(ctx, base);
  }
}

// Suspend half of the same context system: logs the block and caller so
// suspend/resume pairs can be correlated.
REX_HOOK_RAW(sub_824726C0) {
  static std::atomic<int> counter{};
  if (ShouldLog(counter)) {
    const u32 block = ctx.r3.u32;
    REXCPU_INFO("sub_824726C0 #{} entry: caller_lr={:08x} r4={:08x} r5={:08x} block={:08x} "
                "[b+312]={:08x}",
                counter.load(std::memory_order_relaxed), static_cast<u32>(ctx.lr), ctx.r4.u32,
                ctx.r5.u32, block, REX_LOAD_U32(block + 312));
  }
  __imp__sub_824726C0(ctx, base);
  if (ShouldLog(counter)) {
    REXCPU_INFO("sub_824726C0 exit: r3={:08x}", ctx.r3.u32);
  }
}

// ============================================================================
// Temporary diagnostics kept for the verification run.
// ============================================================================

REX_HOOK_RAW(sub_822FD910) {
  static std::atomic<int> counter{};
  const bool trace = ShouldLog(counter);
  const u32 r1_in = ctx.r1.u32;
  const u32 r31_in = ctx.r31.u32;
  if (trace) {
    REXCPU_INFO("sub_822FD910 entry #{}: r1={:08x} r3={:08x} r31={:08x}", counter.load(
                    std::memory_order_relaxed),
                r1_in, ctx.r3.u32, r31_in);
  }
  __imp__sub_822FD910(ctx, base);
  if (trace) {
    REXCPU_INFO("sub_822FD910 exit  #{}: r3={:08x} r31={:08x} (entry r31={:08x}) "
                "r1={:08x} (entry {:08x})",
                counter.load(std::memory_order_relaxed), ctx.r3.u32, ctx.r31.u32, r31_in,
                ctx.r1.u32, r1_in);
  }
}

// Entry probes for the remaining static-audit ABI violators (functions that
// write r26-r31 across further calls without saving them; they may matter
// on other code paths).
#define RRXX_PROBE(name)                                                         \
  REX_HOOK_RAW(name) {                                                            \
    static std::atomic<int> counter_##name{};                                     \
    if (ShouldLog(counter_##name)) {                                              \
      REXCPU_INFO("probe: " #name " called: r1={:08x} r3={:08x} r31={:08x}",      \
                  ctx.r1.u32, ctx.r3.u32, ctx.r31.u32);                           \
    }                                                                              \
    __imp__##name(ctx, base);                                                     \
  }

RRXX_PROBE(sub_822D6234)
RRXX_PROBE(sub_822DA0C0)
RRXX_PROBE(sub_822DA340)
RRXX_PROBE(sub_822D6208)