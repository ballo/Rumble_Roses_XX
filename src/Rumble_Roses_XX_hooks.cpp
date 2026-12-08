// Rumble_Roses_XX - ReXGlue Recompiled Project

#include <atomic>
#include <chrono>
#include <pthread.h>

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

// Busy-wait experiment counters (consumed and reset by the pump summary):
// inner-loop iterations of the watchdog sub_82072168 and entries into the
// single-pass checker sub_8206ECA8. g_wdog_calls doubles as the watchdog
// sampling sequence number.
std::atomic<u64> g_wdog_calls{};
std::atomic<u64> g_eca8_calls{};
// Id of the currently-executing sub_8206ECA8 invocation; watchdog samples
// tag themselves with it for correlation.
std::atomic<u64> g_cur_eca8_id{};
// Round 3 (consumer identification): last observed queue read position and
// the writer-attribution records filled by the sub_8206EA88/sub_8206F568
// observers.
std::atomic<u32> g_last_r{};
std::atomic<u64> g_ea88_writer_tid{};
std::atomic<u32> g_ea88_writer_lr{};
std::atomic<u64> g_f568_writer_tid{};
std::atomic<u32> g_f568_writer_lr{};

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

// ============================================================================
// Experiment: video-worker busy-wait validation (approved, read-only hooks).
//
// Hook 1 counts sub_820804F0 entries. The function has a single exit and
// every path executes __imp__VdSwap (recomp.39.cpp:1095), so the entry rate
// equals the VdSwap/presentation-attempt frequency.
//
// Hook 2 samples the pump sub_8206F020 (the caller that re-invokes the
// single-pass checker sub_8206ECA8). Per call it snapshots the queue state
// fields (W=[obj+10396] write position, R=[[obj+10384]] control-block head,
// flag=[obj+13536] fill-blocker) plus the current thread's kernel_time via
// r13 -> +0x100 (current_thread) -> +0x58, and classifies the iteration as
// w_advanced / r_advanced / no_change. Aggregated one line per 2^16 calls
// plus a baseline line at startup; no per-call logging, no timers/threads.
//
// Decision table (see investigation report):
//   W/R advancing with frame boundaries + no_change between  -> intentional
//      pacing busy-wait (H1);  W/R advancing only in bursts -> waiting on
//      independently progressing producer (H2);  W and R static while calls
//      and kt climb, or flag stuck nonzero                    -> polling a
//      dead condition (H3).
// ============================================================================

// Busy-wait exit-condition experiment (round 2, observational only).
//
// Watchdog sub_82072168: counts every call (rides the pump summary) and
// samples 1-in-2^24 (~4-5 lines/s at the measured ~79M calls/s) recording
// its inputs (rec+0 obj, rec+4 stored kernel_time, rec+8 observed R), the
// live queue W/R, the pause flag byte [obj+10433], kernel_time, the
// containing ECA8 invocation id and the caller lr — then the return value.
// Pure reads before the call; ctx.r3 read after; nothing written.
REX_HOOK_RAW(sub_82072168) {
  const u64 n = g_wdog_calls.fetch_add(1, std::memory_order_relaxed) + 1;
  // Round 3: high-resolution R-change detector. Runs inside the worker's
  // spin loop, so sampling 1-in-64 (~0.8us at the measured rate) timestamps
  // barrier releases to microsecond precision. Pure reads.
  if ((n & 0x3F) == 0) {
    const u32 rec_d = ctx.r3.u32;
    if (rec_d != 0) {
      const u32 obj_d = REX_LOAD_U32(rec_d + 0);
      if (obj_d != 0) {
        const u32 p_d = REX_LOAD_U32(obj_d + 10384);
        if (p_d != 0) {
          const u32 r_now = REX_LOAD_U32(p_d + 0);
          const u32 r_prev = g_last_r.exchange(r_now, std::memory_order_relaxed);
          if (r_now != r_prev) {
            REXCPU_INFO("rmove prev={:08x} new={:08x} P={:08x} eca8={} wseq={:08x} "
                        "ea88_tid={:016x} ea88_lr={:08x} f568_tid={:016x} f568_lr={:08x}",
                        r_prev, r_now, p_d, g_cur_eca8_id.load(std::memory_order_relaxed), n,
                        g_ea88_writer_tid.load(std::memory_order_relaxed),
                        g_ea88_writer_lr.load(std::memory_order_relaxed),
                        g_f568_writer_tid.load(std::memory_order_relaxed),
                        g_f568_writer_lr.load(std::memory_order_relaxed));
          }
        }
      }
    }
  }
  if ((n & 0xFFFFFF) == 0) {
    const u32 rec = ctx.r3.u32;
    u32 obj = 0;
    u32 stored = 0;
    u32 rec_r = 0;
    u32 kt = 0;
    u32 cur_r = 0;
    u32 cur_w = 0;
    u32 flag_byte = 0;
    if (rec != 0) {
      obj = REX_LOAD_U32(rec + 0);
      stored = REX_LOAD_U32(rec + 4);
      rec_r = REX_LOAD_U32(rec + 8);
      if (obj != 0) {
        cur_w = REX_LOAD_U32(obj + 10396);
        flag_byte = REX_LOAD_U8(obj + 10433);
        const u32 p = REX_LOAD_U32(obj + 10384);
        if (p != 0) {
          cur_r = REX_LOAD_U32(p + 0);
        }
      }
    }
    const u32 ct = REX_LOAD_U32(ctx.r13.u32 + 0x100);
    if (ct != 0) {
      kt = REX_LOAD_U32(ct + 0x58);
    }
    const u64 eid = g_cur_eca8_id.load(std::memory_order_relaxed);
    const u32 caller_lr = static_cast<u32>(ctx.lr);
    __imp__sub_82072168(ctx, base);
    REXCPU_INFO("wdog seq={:08x} eca8={} ret={} elapsed={} kt={} recR={:08x} R={:08x} "
                "W={:08x} flagb={:02x} caller_lr={:08x}",
                n, eid, ctx.r3.u32, kt - stored, kt, rec_r, cur_r, cur_w, flag_byte, caller_lr);
  } else {
    __imp__sub_82072168(ctx, base);
  }
}

// Checker sub_8206ECA8: assigns each invocation an id (tagged onto watchdog
// samples), counts entries (rides the pump summary), and samples 1-in-64
// invocations (~13 lines/s at ~840/s) with entry/exit snapshots: caller r4
// (the external X target when nonzero; otherwise X = claimed W), W/R before
// and after, kernel_time before/after, watchdog spins consumed, and wall
// duration. X is otherwise an ECA8-internal local; W at entry equals the
// claimed watermark on the common r4==0 path.
REX_HOOK_RAW(sub_8206ECA8) {
  static std::atomic<u64> id_seq{};
  const u64 id = id_seq.fetch_add(1, std::memory_order_relaxed) + 1;
  g_eca8_calls.fetch_add(1, std::memory_order_relaxed);
  g_cur_eca8_id.store(id, std::memory_order_relaxed);
  const u32 obj = ctx.r3.u32;
  const u32 r4_arg = ctx.r4.u32;
  const bool sample = obj != 0 && (id & 0x3F) == 1;
  u32 w0 = 0;
  u32 r0 = 0;
  u32 kt0 = 0;
  u64 spins0 = 0;
  std::chrono::steady_clock::time_point t0{};
  if (sample) {
    w0 = REX_LOAD_U32(obj + 10396);
    const u32 p = REX_LOAD_U32(obj + 10384);
    if (p != 0) {
      r0 = REX_LOAD_U32(p + 0);
    }
    const u32 ct = REX_LOAD_U32(ctx.r13.u32 + 0x100);
    if (ct != 0) {
      kt0 = REX_LOAD_U32(ct + 0x58);
    }
    spins0 = g_wdog_calls.load(std::memory_order_relaxed);
    t0 = std::chrono::steady_clock::now();
  }
  __imp__sub_8206ECA8(ctx, base);
  if (sample) {
    u32 w1 = 0;
    u32 r1 = 0;
    u32 kt1 = 0;
    w1 = REX_LOAD_U32(obj + 10396);
    const u32 p = REX_LOAD_U32(obj + 10384);
    if (p != 0) {
      r1 = REX_LOAD_U32(p + 0);
    }
    const u32 ct = REX_LOAD_U32(ctx.r13.u32 + 0x100);
    if (ct != 0) {
      kt1 = REX_LOAD_U32(ct + 0x58);
    }
    const u64 spins1 = g_wdog_calls.load(std::memory_order_relaxed);
    const auto dur_us = std::chrono::duration_cast<std::chrono::microseconds>(
                            std::chrono::steady_clock::now() - t0).count();
    const u32 p_addr = REX_LOAD_U32(obj + 10384);
    REXCPU_INFO("eca8 id={} r4={:08x} dur_us={} spins={} kt {}->{} W {:08x}->{:08x} "
                "R {:08x}->{:08x} P={:08x}",
                id, r4_arg, dur_us, spins1 - spins0, kt0, kt1, w0, w1, r0, r1, p_addr);
  }
}

// Round 3 (consumer identification): observe whether a call to the two
// statically-proven [P+0] writers actually moves the queue read position,
// and if so record the host thread and guest caller. Pure reads; no
// behavior change. sub_8206EA88 (item commit) and sub_8206F568 (queue
// rebase) both take obj in r3 at entry.
REX_HOOK_RAW(sub_8206EA88) {
  const u32 obj = ctx.r3.u32;
  u32 p = 0;
  u32 r_before = 0;
  if (obj != 0) {
    p = REX_LOAD_U32(obj + 10384);
    if (p != 0) {
      r_before = REX_LOAD_U32(p + 0);
    }
  }
  const u32 lr_in = static_cast<u32>(ctx.lr);
  __imp__sub_8206EA88(ctx, base);
  if (p != 0) {
    const u32 r_after = REX_LOAD_U32(p + 0);
    if (r_after != r_before) {
      const u64 tid = reinterpret_cast<uint64_t>(pthread_self());
      g_ea88_writer_tid.store(tid, std::memory_order_relaxed);
      g_ea88_writer_lr.store(lr_in, std::memory_order_relaxed);
      REXCPU_INFO("ea88 advanced R: P={:08x} {:08x}->{:08x} tid={:016x} lr={:08x}", p,
                  r_before, r_after, tid, lr_in);
    }
  }
}

REX_HOOK_RAW(sub_8206F568) {
  const u32 obj = ctx.r3.u32;
  u32 p = 0;
  u32 r_before = 0;
  if (obj != 0) {
    p = REX_LOAD_U32(obj + 10384);
    if (p != 0) {
      r_before = REX_LOAD_U32(p + 0);
    }
  }
  const u32 lr_in = static_cast<u32>(ctx.lr);
  __imp__sub_8206F568(ctx, base);
  if (p != 0) {
    const u32 r_after = REX_LOAD_U32(p + 0);
    if (r_after != r_before) {
      const u64 tid = reinterpret_cast<uint64_t>(pthread_self());
      g_f568_writer_tid.store(tid, std::memory_order_relaxed);
      g_f568_writer_lr.store(lr_in, std::memory_order_relaxed);
      REXCPU_INFO("f568 advanced R: P={:08x} {:08x}->{:08x} tid={:016x} lr={:08x}", p,
                  r_before, r_after, tid, lr_in);
    }
  }
}

REX_HOOK_RAW(sub_820804F0) {
  static std::atomic<u64> total{};
  static std::atomic<u64> last_report{};
  static std::chrono::steady_clock::time_point last_time{};
  const u64 n = total.fetch_add(1, std::memory_order_relaxed) + 1;
  // Time-gated summary, at most ~2 lines/s; the clock is only read on 1-in-64
  // candidates because the expected rate is at presentation frequency.
  if ((n & 0x3F) == 0) {
    const auto now = std::chrono::steady_clock::now();
    if (last_time.time_since_epoch().count() == 0) {
      // First candidate: establish the baseline instead of skipping forever.
      last_time = now;
      last_report.store(n, std::memory_order_relaxed);
      REXCPU_INFO("frame-iter(=VdSwap): baseline total={}", n);
    } else {
      const auto dt_ms =
          std::chrono::duration_cast<std::chrono::milliseconds>(now - last_time).count();
      if (dt_ms >= 500) {
        const u64 prev = last_report.exchange(n, std::memory_order_relaxed);
        REXCPU_INFO("frame-iter(=VdSwap): total={} window={} dt_ms={} rate_hz={}", n, n - prev,
                    dt_ms, dt_ms > 0 ? (n - prev) * 1000 / static_cast<u64>(dt_ms) : 0);
        last_time = now;
      }
    }
  }
  __imp__sub_820804F0(ctx, base);
}

REX_HOOK_RAW(sub_8206F020) {
  static std::atomic<u64> calls{};
  static std::atomic<u64> w_adv{};
  static std::atomic<u64> r_adv{};
  static std::atomic<u64> no_chg{};
  static std::atomic<u64> flag_blk{};
  static std::atomic<u32> prev_w{};
  static std::atomic<u32> prev_r{};
  static std::atomic<u64> last_report{};
  static std::chrono::steady_clock::time_point last_time{};

  const u32 obj = ctx.r3.u32;
  u32 w = 0;
  u32 r = 0;
  u32 flag = 0;
  u32 kt = 0;
  if (obj != 0) {
    w = REX_LOAD_U32(obj + 10396);
    flag = REX_LOAD_U32(obj + 13536);
    const u32 p = REX_LOAD_U32(obj + 10384);
    if (p != 0) {
      r = REX_LOAD_U32(p);
    }
    const u32 ct = REX_LOAD_U32(ctx.r13.u32 + 0x100);
    if (ct != 0) {
      kt = REX_LOAD_U32(ct + 0x58);
    }
  }
  const u64 n = calls.fetch_add(1, std::memory_order_relaxed) + 1;
  const u32 pw = prev_w.exchange(w, std::memory_order_relaxed);
  const u32 pr = prev_r.exchange(r, std::memory_order_relaxed);
  if (w != pw) {
    w_adv.fetch_add(1, std::memory_order_relaxed);
  } else if (r != pr) {
    r_adv.fetch_add(1, std::memory_order_relaxed);
  } else {
    no_chg.fetch_add(1, std::memory_order_relaxed);
  }
  if (flag != 0) {
    flag_blk.fetch_add(1, std::memory_order_relaxed);
  }
  // Baseline at the first call; thereafter check the clock on every 64th
  // call (cheap at the measured ~21 calls/s in matches) and emit at most one
  // line per second, so the report rate is independent of the pump rate.
  if (n == 1 || (n & 0x3F) == 0) {
    const auto now = std::chrono::steady_clock::now();
    const bool established = last_time.time_since_epoch().count() != 0;
    const auto dt_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - last_time).count();
    if (n == 1 || (established && dt_ms >= 1000)) {
      const u64 prev = last_report.exchange(n, std::memory_order_relaxed);
      REXCPU_INFO("pump: total={} window={} dt_ms={} rate_khz={} w_adv={} r_adv={} no_chg={} "
                  "flag_blk={} W={:08x} R={:08x} flag={} kt={} wdog={} eca8={}",
                  n, n - prev, dt_ms,
                  dt_ms > 0 ? (n - prev) / (dt_ms * 1024 / 1000 + 1) : 0,
                  w_adv.load(std::memory_order_relaxed), r_adv.load(std::memory_order_relaxed),
                  no_chg.load(std::memory_order_relaxed), flag_blk.load(std::memory_order_relaxed),
                  w, r, flag, kt,
                  g_wdog_calls.exchange(0, std::memory_order_relaxed),
                  g_eca8_calls.exchange(0, std::memory_order_relaxed));
      last_time = now;
    } else if (!established) {
      last_time = now;
      last_report.store(n, std::memory_order_relaxed);
    }
  }
  __imp__sub_8206F020(ctx, base);
}