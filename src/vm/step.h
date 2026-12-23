// src/vm/step.h
// Copyright 2026 Mike Miller
// SPDX-License-Identifier: Apache-2.0
//
// Running a program an instruction at a time. A front end's --step=FILE writes
// the VM's state to FILE before each instruction it stops at, one JSON object
// to a line, and the Mac app's Code Explorer reads it:
//
//   {"step":N, "at":, "line":, "file":, "frames":, "globals":}
//     step     instructions run so far
//     at       the instruction about to run; line and file as in explore.h
//     frames   [{"name", "routine", "at", "line", "locals":, "stack":}...], the main program
//              first; routine is where its code starts, at the instruction it is in,
//              locals [{"slot", "name", "type", "value"}...], stack [{"type", "value"}...]
//              what it has pushed and not used yet, the top last
//     globals  [{"slot", "name", "type", "value"}...]
//   {"ended":true, "step":N, "globals":}     last; missing when the program was killed or
//                                            called for the process to end
//
// With --step-from=FILE too it waits after each of those for a line of FILE:
//
//   step        run one instruction
//   line        run to another line of the program, into the routines it calls
//   over        the same, without stopping in the routines it calls
//   out         run until the routine returns
//   to N        run to the instruction at N
//   until N     run to line N
//   run         run on; any other command stops it, "pause" at once
//
// Both may be named pipes. When FILE ends the program runs on, without --step's cost.
// Without --step-from it stops, and writes, at every instruction. Only the program's
// first thread is stepped. A fused run (explore.h) is stepped as what it was made of.

#ifndef PSCAL_STEP_H
#define PSCAL_STEP_H

#include <stdbool.h>

struct VM_s;

// Before each parse of the command line, as the apps run many programs in a process.
void pscalStepReset(void);
// Takes the two options above; the caller must compile, not load, the program then.
bool pscalStepOption(const char *arg);
bool pscalStepWanted(void);

// Between initVM and the run. False, with the reason on standard error, when a file can't be opened.
bool pscalStepAttach(struct VM_s *vm);
// The dispatch loop's, before each instruction: false when the run was interrupted.
bool pscalStepAt(struct VM_s *vm);
// freeVM's.
void pscalStepDetach(struct VM_s *vm);

#endif
