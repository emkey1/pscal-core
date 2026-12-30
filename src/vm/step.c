// src/vm/step.c
// Copyright 2026 Mike Miller
// SPDX-License-Identifier: Apache-2.0
//
// What it writes and reads is in step.h.

#include "vm/step.h"

#include "backend_ast/builtin.h"
#include "compiler/bytecode.h"
#include "compiler/explore.h"
#include "core/utils.h"
#include "symbol/symbol.h"
#include "vm/vm.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#include "common/path_virtualization.h" // the files are the VM's in the apps

#define STEP_MAX_ELEMENTS 100   // of an array, a record or a set
#define STEP_MAX_TEXT 2000      // of one value, in bytes
#define STEP_MAX_DEPTH 4        // values within values
#define STEP_LOOK_EVERY 1024    // instructions between looks for a command while running on

typedef enum { STEP_ONE, STEP_LINE, STEP_OVER, STEP_OUT, STEP_TO, STEP_UNTIL, STEP_RUN } StepMode;

typedef struct PscalStepper {
    FILE *out;
    int in;              // -1: stop everywhere and wait nowhere. Not a FILE, whose descriptor in the
                         // apps is the host's, and poll and read there take the task's
    char command[64];    // read so far
    size_t command_length;
    unsigned long long steps;
    StepMode mode;
    int target;          // STEP_TO's instruction, STEP_UNTIL's line
    int line, depth;     // where the last stop was
    int last_line;       // of the instruction before
    bool ran_on;         // the reader is gone: stop nowhere (--max-steps may still count)
} Stepper;

static PSCAL_THREAD_LOCAL const char *s_step_out = NULL;
static PSCAL_THREAD_LOCAL const char *s_step_in = NULL;

void pscalStepReset(void) { s_step_out = s_step_in = NULL; }
bool pscalStepWanted(void) { return s_step_out != NULL; }

bool pscalStepOption(const char *arg) {
    if (strncmp(arg, "--step=", 7) == 0) {
        s_step_out = arg + 7;
        pscalExploreKeepLocals();
        return true;
    }
    if (strncmp(arg, "--step-from=", 12) == 0) {
        s_step_in = arg + 12;
        return true;
    }
    return false;
}

// --- Values ---

static void writeInner(FILE *out, const Value *value, int depth);

static void writeArray(FILE *out, const Value *value, int depth) {
    const ArrayObj *array = PSCAL_VALUE_PTR(*value, ArrayObj);
    int total = array ? calculateArrayTotalSize(value) : 0;
    fputc('[', out);
    for (int i = 0; i < total && i < STEP_MAX_ELEMENTS && ftell(out) < STEP_MAX_TEXT; i++) {
        if (i > 0) fputs(", ", out);
        if (array->is_packed) {
            if (!array->raw) break;
            fprintf(out, "%u", array->raw[i]);
        } else {
            if (!array->elements) break;
            writeInner(out, &array->elements[i], depth + 1);
        }
    }
    fputs(total > STEP_MAX_ELEMENTS ? ", ...]" : "]", out);
}

static void writeInner(FILE *out, const Value *value, int depth) {
    switch (value->type) {
        case TYPE_STRING:
        case TYPE_UNICODE_STRING: {
            const StringObj *text = PSCAL_VALUE_PTR(*value, StringObj);
            const char *buffer = text && text->buffer ? text->buffer : "";
            size_t length = strlen(buffer);
            fprintf(out, "'%.*s%s", (int)(length > STEP_MAX_TEXT ? STEP_MAX_TEXT : length), buffer,
                    length > STEP_MAX_TEXT ? "...'" : "'");
            return;
        }
        case TYPE_CHAR:
        case TYPE_WIDECHAR:
            if (AS_CHAR(*value) < 0x20) {
                fprintf(out, "#%d", AS_CHAR(*value));
                return;
            }
            fputc('\'', out);
            printValueToStream(*value, out);
            fputc('\'', out);
            return;
        case TYPE_ARRAY:
            if (depth < STEP_MAX_DEPTH) writeArray(out, value, depth);
            else fputs("[...]", out);
            return;
        case TYPE_RECORD: {
            const RecordObj *record = PSCAL_VALUE_PTR(*value, RecordObj);
            fputc('(', out);
            int count = 0;
            for (FieldValue *field = record ? record->fields : NULL; field; field = field->next) {
                if (count++ > 0) fputs(", ", out);
                if (depth >= STEP_MAX_DEPTH || count > STEP_MAX_ELEMENTS || ftell(out) >= STEP_MAX_TEXT) {
                    fputs("...", out);
                    break;
                }
                if (field->name) fprintf(out, "%s: ", field->name); // an object's hidden ones have none
                writeInner(out, fieldValueStorageConst(field), depth + 1); // the other one may change a variant record
            }
            fputc(')', out);
            return;
        }
        case TYPE_POINTER: {
            const PointerObj *pointer = PSCAL_VALUE_PTR(*value, PointerObj);
            // Not AS_POINTER: that makes a pointer into a variant record the record's active field.
            const Value *target = pointer ? pointer->address : NULL;
            if (pointer && pointer->overlay_record) {
                fputs("-> ...", out);
                return;
            }
            if (!target) {
                fputs("nil", out);
                return;
            }
            fputs("-> ", out);
            bool opaque = isPointerSentinel(pointer->base_type_node) && pointer->base_type_node != OWNED_POINTER_SENTINEL;
            if (opaque || depth >= STEP_MAX_DEPTH) fputs("...", out);
            else writeInner(out, target, depth + 1);
            return;
        }
        case TYPE_VOID:
        case TYPE_UNKNOWN:
            return; // nothing in it yet
        default:
            printValueToStream(*value, out);
    }
}

static void writeValue(FILE *out, const Value *value) {
    char *text = NULL;
    size_t length = 0;
    FILE *memory = open_memstream(&text, &length);
    if (memory) {
        // Another thread of the program may be giving it a new value: it does so holding these.
        pthread_mutex_lock(&value_cell_mutex);
        pthread_mutex_lock(&dynamic_array_refcount_mutex);
        writeInner(memory, value, 0);
        pthread_mutex_unlock(&dynamic_array_refcount_mutex);
        pthread_mutex_unlock(&value_cell_mutex);
        if (fclose(memory) != 0) length = 0;
    }
    const char *type = varTypeToString(value->type);
    fputs("\"type\":", out);
    pscalWriteJsonString(out, type, strlen(type));
    fputs(",\"value\":", out);
    pscalWriteJsonString(out, text ? text : "", text ? length : 0);
    free(text);
    fputc('}', out);
}

// --- The state ---

static int lineAt(const BytecodeChunk *chunk, int at) {
    return chunk->lines && at >= 0 && at < chunk->count ? chunk->lines[at] : 0;
}

// The module an instruction comes from, or NULL for the program itself.
static const char *fileAt(const BytecodeChunk *chunk, int at) {
    const char *file = NULL;
    for (int i = 0; i < chunk->file_span_count && chunk->file_spans[i].start <= at; i++) file = chunk->file_spans[i].path;
    return file;
}

static void writeGlobals(FILE *out, const BytecodeChunk *chunk) {
    fputs(",\"globals\":[", out);
    bool first = true;
    for (int i = 0; chunk && i < chunk->global_slot_count; i++) {
        const Symbol *symbol = chunk->global_slots[i].symbol;
        if (!symbol || !symbol->value) continue;
        const char *name = chunk->global_slot_names && chunk->global_slot_names[i] ? pscalPlainName(chunk->global_slot_names[i]) : "";
        fprintf(out, "%s{\"slot\":%d,\"name\":", first ? "" : ",", i);
        first = false;
        pscalWriteJsonString(out, name, strlen(name));
        fputc(',', out);
        writeValue(out, symbol->value);
    }
    fputc(']', out);
}

static void writeFrame(FILE *out, const VM *vm, int index, int at) {
    const CallFrame *frame = &vm->frames[index];
    const Symbol *routine = frame->function_symbol;
    const char *name = routine && routine->name ? pscalPlainName(routine->name) : "";
    int start = routine ? routine->bytecode_address : 0;
    int line = lineAt(vm->chunk, at);
    fputs("{\"name\":", out);
    pscalWriteJsonString(out, name, strlen(name));
    fprintf(out, ",\"routine\":%d,\"at\":%d", start, at);
    if (line > 0) fprintf(out, ",\"line\":%d", line);

    const Value *end = index + 1 < vm->frameCount ? vm->frames[index + 1].slots : vm->stackTop;
    const Value *locals_end = frame->slots + frame->slotCount;
    if (locals_end > end) locals_end = end;
    fputs(",\"locals\":[", out);
    bool first = true;
    for (const Value *slot = frame->slots; slot < locals_end; slot++) {
        const char *local = pscalExploreLocalName(start, (int)(slot - frame->slots), line);
        if (!local) continue; // the compiler's own
        // A result it has a slot for and the language doesn't use.
        if (VALUE_TYPE(*slot) == TYPE_NIL && (strcasecmp(local, name) == 0 || strcasecmp(local, "result") == 0)) continue;
        fprintf(out, "%s{\"slot\":%d,\"name\":", first ? "" : ",", (int)(slot - frame->slots));
        first = false;
        pscalWriteJsonString(out, local, strlen(local));
        fputc(',', out);
        writeValue(out, slot);
    }
    fputs("],\"stack\":[", out);
    for (const Value *slot = locals_end; slot < end; slot++) {
        fputs(slot == locals_end ? "{" : ",{", out);
        writeValue(out, slot);
    }
    fputs("]}", out);
}

static void writeState(Stepper *stepper, const VM *vm, int at) {
    FILE *out = stepper->out;
    fprintf(out, "{\"step\":%llu,\"at\":%d", stepper->steps, at);
    int line = lineAt(vm->chunk, at);
    const char *file = fileAt(vm->chunk, at);
    if (line > 0) fprintf(out, ",\"line\":%d", line);
    if (file) {
        fputs(",\"file\":", out);
        pscalWriteJsonString(out, file, strlen(file));
    }
    fputs(",\"frames\":[", out);
    for (int i = 0; i < vm->frameCount; i++) {
        if (i > 0) fputc(',', out);
        // A caller is in the call that its callee returns from.
        const uint8_t *back = i + 1 < vm->frameCount ? vm->frames[i + 1].return_address : NULL;
        writeFrame(out, vm, i, back && back > vm->chunk->code ? (int)(back - vm->chunk->code) - 1 : at);
    }
    fputc(']', out);
    writeGlobals(out, vm->chunk);
    fputs("}\n", out);
    fflush(out);
}

// --- Commands ---

// The next whole line of commands: 1, or 0 when there is none yet, or -1 at the end of them.
static int readCommand(Stepper *stepper, int wait_ms) {
    int fd = stepper->in;
    for (;;) {
        struct pollfd ready = {.fd = fd, .events = POLLIN};
        int count = poll(&ready, 1, wait_ms);
        if (count < 0 && errno != EINTR) return -1;
        if (count <= 0) return 0;
        char c;
        ssize_t got = read(fd, &c, 1);
        if (got < 0 && (errno == EINTR || errno == EAGAIN)) return 0;
        if (got <= 0) return -1;
        if (c != '\n') {
            if (stepper->command_length + 1 < sizeof(stepper->command)) stepper->command[stepper->command_length++] = c;
            continue;
        }
        stepper->command[stepper->command_length] = '\0';
        stepper->command_length = 0;
        return 1;
    }
}

static bool takeCommand(Stepper *stepper) {
    static const struct { const char *name; StepMode mode; } names[] = {
        {"step", STEP_ONE}, {"line", STEP_LINE}, {"over", STEP_OVER}, {"out", STEP_OUT}, {"run", STEP_RUN},
    };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        if (strcmp(stepper->command, names[i].name) == 0) {
            stepper->mode = names[i].mode;
            return true;
        }
    }
    if (sscanf(stepper->command, "to %d", &stepper->target) == 1) {
        stepper->mode = STEP_TO;
        return true;
    }
    if (sscanf(stepper->command, "until %d", &stepper->target) == 1) {
        stepper->mode = STEP_UNTIL;
        return true;
    }
    return false; // "pause", or one it doesn't know: stay
}

static bool arrived(const Stepper *stepper, const VM *vm, int at, int line) {
    bool own_line = line > 0 && !fileAt(vm->chunk, at);
    bool other_line = own_line && (line != stepper->line || vm->frameCount != stepper->depth);
    switch (stepper->mode) {
        case STEP_ONE: return true;
        case STEP_LINE: return other_line;
        case STEP_OVER: return other_line && vm->frameCount <= stepper->depth;
        case STEP_OUT: return vm->frameCount < stepper->depth;
        case STEP_TO: return at == stepper->target;
        case STEP_UNTIL: return own_line && line == stepper->target && stepper->last_line != line;
        case STEP_RUN: return false;
    }
    return true;
}

bool pscalStepAt(VM *vm) {
    Stepper *stepper = vm->stepper;
    if (stepper->ran_on) return true;
    int at = (int)(vm->lastInstruction - vm->chunk->code);
    int line = lineAt(vm->chunk, at);
    bool stop = arrived(stepper, vm, at, line);
    stepper->last_line = line;
    if (!stop && stepper->in >= 0 && stepper->steps % STEP_LOOK_EVERY == 0) {
        int got = readCommand(stepper, 0);
        if (got < 0) goto run_on;
        stop = got > 0;
    }
    if (stop) {
        // What the program has written so far is on the screen when it stops.
        pscalRuntimeVmFlushOutput();
        fflush(stdout);
        writeState(stepper, vm, at);
        stepper->line = line;
        stepper->depth = vm->frameCount;
        while (stepper->in >= 0) {
            int got = readCommand(stepper, 50);
            if (got < 0) goto run_on;
            if (got > 0 && takeCommand(stepper)) break;
            if (got == 0 && vmStepInterrupted(vm)) return false;
        }
    }
    stepper->steps++;
    return true;

run_on:
    stepper->ran_on = true;
    if (vm->step_limit == 0) vm->trace_head_instructions = 0;
    return true;
}

// --- Start and end ---

bool pscalStepAttach(VM *vm) {
    if (!s_step_out) {
        if (!s_step_in) return true;
        fputs("--step-from needs --step.\n", stderr);
        return false;
    }
    Stepper *stepper = calloc(1, sizeof(*stepper));
    if (!stepper) {
        fputs("Out of memory for --step.\n", stderr);
        return false;
    }
    stepper->in = -1;
    const char *failed = NULL;
    if (!(stepper->out = fopen(s_step_out, "w"))) failed = s_step_out;
    else if (s_step_in && (stepper->in = open(s_step_in, O_RDONLY | O_CLOEXEC)) < 0) failed = s_step_in;
    if (failed) {
        fprintf(stderr, "%s: %s\n", failed, strerror(errno));
        if (stepper->out) fclose(stepper->out);
        free(stepper);
        return false;
    }
    vm->stepper = stepper;
    vm->trace_head_instructions = VM_WATCH_ONLY;
    return true;
}

void pscalStepDetach(VM *vm) {
    Stepper *stepper = vm->stepper;
    if (!stepper) return;
    vm->stepper = NULL;
    fprintf(stepper->out, "{\"ended\":true,\"step\":%llu", stepper->steps);
    writeGlobals(stepper->out, vm->chunk);
    fputs("}\n", stepper->out);
    fclose(stepper->out);
    if (stepper->in >= 0) close(stepper->in);
    free(stepper);
    pscalExploreForgetLocals();
}
