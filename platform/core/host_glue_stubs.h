/* host_glue_stubs.h — the coverage/diag externs a legacy host links against
 * but cannot define.
 *
 * THE PROBLEM
 * platform/native/session-host.c is the one session host every title links.
 * Two runtime-gated features were added to it: --coverage (dump_interp_coverage,
 * the AOT-vs-interpreter cycle report) and --diag (dump_diag, the post-mortem
 * JSON). Both call seven snesrecomp-runner internals — the four coverage
 * accessors and the three post-mortem dump functions. The snesrecomp framework
 * defines all seven (its runner/src tree is globbed into every snesrecomp
 * build), so those eight titles link unchanged.
 *
 * The two legacy engines do not. lakesnes (topgear, topgear2, topgear3000) and
 * gbarecomp (aw1, aw2) are not snesrecomp builds at all: their adapters
 * implement the platform's sim ABI (platform/core/sim_core.h) directly over
 * their own engine, and there is no runner in the link to answer the seven.
 * The references are ordinary external calls from session-host.o, so the link
 * fails on all five titles even though no code path can ever reach them.
 *
 * THE FIX, AND WHY IT SITS HERE
 * session-host.c is engine-agnostic and links unmodified into every title; the
 * legacy build scripts already solve the same class of problem the same way —
 * the adapter supplies the snesrecomp-era externs session-host.c declares
 * (g_ram, RtlGetPadState, RtlPlayerCount) under its glue macro. This header
 * extends that arrangement to the seven newer externs, so the coverage/diag
 * features resolve to no-ops on the engines that have no interpreter-share
 * counters to report, and the link closes.
 *
 * WHY THE GLUE MACRO IS THE RIGHT GATE
 * AW_HOST_GLUE and TG_HOST_GLUE are defined by the legacy NATIVE build scripts
 * (platform/native/build-aw.sh, build-aw2.sh, build-topgear.sh) and by nothing
 * else. Each of the three exclusion paths this must not touch is therefore
 * excluded by construction, with no new condition to keep in step:
 *
 *   - The eight snesrecomp titles. build-core.sh's GLUE is sim_core.c +
 *     host_contract.c + session-host.c + aot_resume_sentinel.c; it never
 *     compiles a legacy adapter, so it never sees this header. Those builds
 *     keep linking the runner's real definitions — the coverage and diag
 *     features stay fully functional there, byte-for-byte as before.
 *   - The wasm modules. tools/build-topgear-wasm.sh, build-aw-wasm.sh and
 *     build-aw2-wasm.sh compile the SAME adapters without the macro ("the
 *     module never sees session-host's externs"), and they link a wasm entry,
 *     not session-host.c. No stub, no symbol.
 *   - Every default host path. Both features are off unless --coverage/--diag
 *     names a path, so a legacy host started normally never calls any of this.
 *
 * WHY NO-OPS RATHER THAN A GATE IN session-host.c
 * The alternative — #ifdef the seven calls out of session-host.c — would mean
 * threading a new define onto every legacy session-host.c compile line (three
 * scripts, and build-topgear.sh's host TU is shared by all three of its games,
 * so the define would have to be per-engine anyway or it would leak). The
 * adapter route needs no build-script change and keeps the shared host free of
 * engine knowledge, which is the property that has kept this file linkable
 * everywhere since it was written.
 *
 * WHAT THE STUBS ANSWER
 * Zero, and an empty dump. An engine with no interpreter has no interpreted
 * cycle share to publish, so 0 is the truthful answer to "how much of the guest
 * CPU ran interpreted here", not a placeholder: these engines recompile
 * outright, and the honest figure is nil. The three dump functions write
 * nothing, which leaves dump_diag's buffer holding just the "{" it opened — it
 * trims the trailing whitespace and comma and closes the object, so a --diag
 * run on a legacy title produces "{\n}" rather than a malformed file. A legacy
 * title that is ever handed --coverage or --diag gets a valid, empty report and
 * a note on stderr, never a crash and never a number that means nothing.
 *
 * ONE TRANSLATION UNIT PER LINK. The definitions here are external, and each
 * legacy link carries exactly one adapter TU (build-aw.sh and build-aw2.sh each
 * compile one adapter.o; build-topgear.sh compiles one adapter per game and
 * links one at a time). Should a legacy build ever link two adapter TUs
 * together, the duplicate definitions fail the link loudly, naming this header —
 * the correct failure, and the signal to move these into their own stub
 * translation unit the way platform/native/replay_observer_stubs.c does for the
 * replay recorder's hooks.
 */
#ifndef PLATFORM_CORE_HOST_GLUE_STUBS_H
#define PLATFORM_CORE_HOST_GLUE_STUBS_H

#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* Mirror of session-host.c's InterpExecutionShare, field for field. The two
 * declarations live in different translation units, so C compares them by
 * structure: identical members in identical order make them compatible types,
 * which is what lets the adapter's definition answer session-host.c's
 * declaration. Keep this in step with session-host.c's typedef — a member added
 * there and not here would leave the caller reading uninitialised bytes, since
 * the stub zero-fills only what it can see. */
typedef struct {
  uint64_t interp_insns, interp_cycles, cpu_cycles, master_cycles;
  int frame;
  double interp_cycle_pct, aot_cycle_pct;
} InterpExecutionShare;

/* The headline share. Zero-filled: no interpreter ran, so nothing was
 * interpreted and no cycle belongs to the interpreter. */
void InterpExecutionShareGet(InterpExecutionShare *out) {
  if (out) memset(out, 0, sizeof *out);
}

/* The per-page interpreter counters. No page was ever interpreted. */
uint64_t interp816_page_cycles(unsigned page) { (void)page; return 0; }
uint64_t interp816_page_insns(unsigned page) { (void)page; return 0; }

/* The page table's extent. There is no interpreter page table to walk, so the
 * caller's loop runs zero times and the report carries no page rows. */
unsigned interp816_page_count(void) { return 0; }

/* The three post-mortem sections. Each writes nothing: the engine keeps no
 * unresolved-abandon ring, no CPU dispatch log and no execution-share
 * aggregate, so there is no state to describe. */
void CpuUnresolvedAbandonDumpJson(FILE *f) { (void)f; }
void CpuDispatchLogDumpJson(FILE *f) { (void)f; }
void InterpExecutionShareDumpJson(FILE *f) { (void)f; }

#endif /* PLATFORM_CORE_HOST_GLUE_STUBS_H */