// src/compiler/explore.c
// Copyright 2026 Mike Miller
// SPDX-License-Identifier: Apache-2.0
//
// The format is in explore.h.

#include "compiler/explore.h"

#include "core/globals.h"
#include "core/utils.h"
#include "symbol/symbol.h"
#include "vm/vm.h"

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "common/path_virtualization.h" // FILE is the VM's in the apps

#define EXPLORE_VERSION 1
#define EXPLORE_MAX_DEPTH 4000

typedef struct {
    int line, column, at, length;
} ExploreToken;

// One compile's export. Per thread in the apps, where several front ends run at once.
static PSCAL_THREAD_LOCAL struct {
    FILE *out;
    char *text;
    int text_length;
    int *line_starts;
    int line_count;
    ExploreToken *tokens;
    int token_count, token_capacity;
    bool first;      // nothing written yet in the list that is open
    int depth;
} s_explore;

typedef struct {
    int routine, slot, line;
    char *name;
} ExploreLocal;

static PSCAL_THREAD_LOCAL struct {
    bool keep;
    ExploreLocal *all;
    int count, capacity;
} s_locals;

bool pscalExploreActive(void) { return s_explore.out != NULL; }

// --- JSON ---

// The length of the UTF-8 sequence at p, or 0 if it isn't one.
static int utf8Length(const unsigned char *p, size_t left) {
    int n = p[0] < 0x80 ? 1 : p[0] >= 0xC2 && p[0] < 0xE0 ? 2 : (p[0] & 0xF0) == 0xE0 ? 3 : p[0] >= 0xF0 && p[0] < 0xF5 ? 4 : 0;
    if (n == 0 || (size_t)n > left) return 0;
    for (int i = 1; i < n; i++) {
        if ((p[i] & 0xC0) != 0x80) return 0;
    }
    if ((p[0] == 0xE0 && p[1] < 0xA0) || (p[0] == 0xED && p[1] > 0x9F) ||
        (p[0] == 0xF0 && p[1] < 0x90) || (p[0] == 0xF4 && p[1] > 0x8F)) return 0;
    return n;
}

// A byte that isn't UTF-8 goes out as the Latin-1 character it would be.
void pscalWriteJsonString(FILE *out, const char *text, size_t length) {
    const unsigned char *p = (const unsigned char *)text;
    fputc('"', out);
    for (size_t i = 0; i < length;) {
        unsigned char c = p[i];
        int n = utf8Length(p + i, length - i);
        if (c == '"' || c == '\\') {
            fprintf(out, "\\%c", c);
        } else if (c == '\n') {
            fputs("\\n", out);
        } else if (c < 0x20 || c == 0x7F || n == 0) {
            fprintf(out, "\\u%04x", c);
        } else {
            fwrite(p + i, 1, (size_t)n, out);
        }
        i += n > 0 ? (size_t)n : 1;
    }
    fputc('"', out);
}

static void writeString(const char *text, size_t length) { pscalWriteJsonString(s_explore.out, text, length); }

static void writeKeyString(const char *key, const char *text) {
    fprintf(s_explore.out, ",\"%s\":", key);
    writeString(text, strlen(text));
}

static void writePlace(int line, int column) {
    if (pscalFileOfLine(line)) return; // not in the text that is shown
    if (line > 0) fprintf(s_explore.out, ",\"line\":%d", line);
    if (line > 0 && column > 0) fprintf(s_explore.out, ",\"column\":%d", column);
}

static void nextItem(void) {
    if (!s_explore.first) fputc(',', s_explore.out);
    s_explore.first = false;
}

static void endLine(void) {
    fputs("}\n", s_explore.out);
    fflush(s_explore.out);
}

// --- Variables' names ---

void pscalExploreForgetLocals(void) {
    for (int i = 0; i < s_locals.count; i++) free(s_locals.all[i].name);
    free(s_locals.all);
    memset(&s_locals, 0, sizeof(s_locals));
}

void pscalExploreKeepLocals(void) {
    pscalExploreForgetLocals();
    s_locals.keep = true;
}

void pscalExploreLocal(int routine, int slot, const char *name, int line) {
    if (!s_locals.keep || !name || strncmp(name, "__", 2) == 0) return;
    line = pscalPlainLine(line);
    // CLike gives a routine's variables slots ahead of time, and again where they are declared:
    // the later one is the one its code uses.
    for (int i = s_locals.count - 1; i >= 0 && s_locals.all[i].routine == routine; i--) {
        if (s_locals.all[i].line == line && strcmp(s_locals.all[i].name, name) == 0) {
            s_locals.all[i].slot = slot;
            return;
        }
    }
    if (s_locals.count == s_locals.capacity) {
        int capacity = s_locals.capacity ? s_locals.capacity * 2 : 32;
        ExploreLocal *all = realloc(s_locals.all, sizeof(*all) * (size_t)capacity);
        if (!all) return;
        s_locals.all = all;
        s_locals.capacity = capacity;
    }
    char *copy = strdup(pscalPlainName(name));
    if (copy) s_locals.all[s_locals.count++] = (ExploreLocal){routine, slot, line, copy};
}

const char *pscalExploreLocalName(int routine, int slot, int line) {
    const char *name = NULL;
    for (int i = 0; i < s_locals.count; i++) {
        const ExploreLocal *local = &s_locals.all[i];
        if (local->routine == routine && local->slot == slot && (!name || local->line <= line)) name = local->name;
    }
    return name;
}

// --- Start and end ---

static void resetExplore(void) {
    free(s_explore.text);
    free(s_explore.line_starts);
    free(s_explore.tokens);
    memset(&s_explore, 0, sizeof(s_explore));
}

bool pscalExploreOpen(const char *out_path, const char *language, const char *source_path, const char *text) {
    if (s_explore.out && s_explore.out != stdout) fclose(s_explore.out); // A compile that never got to its end.
    resetExplore();
    pscalExploreKeepLocals();
    FILE *out = strcmp(out_path, "-") == 0 ? stdout : fopen(out_path, "w");
    if (!out) {
        fprintf(stderr, "%s: %s\n", out_path, strerror(errno));
        return false;
    }
    size_t length = strlen(text);
    int lines = 1;
    for (size_t i = 0; i < length; i++) lines += text[i] == '\n';
    s_explore.text = strdup(text);
    s_explore.line_starts = malloc(sizeof(int) * (size_t)lines);
    if (!s_explore.text || !s_explore.line_starts) {
        fprintf(stderr, "Out of memory for --explore.\n");
        if (out != stdout) fclose(out);
        resetExplore();
        return false;
    }
    s_explore.line_starts[s_explore.line_count++] = 0;
    for (size_t i = 0; i < length; i++) {
        if (text[i] == '\n') s_explore.line_starts[s_explore.line_count++] = (int)i + 1;
    }
    s_explore.text_length = (int)length;
    s_explore.out = out;
    fprintf(out, "{\"explore\":%d", EXPLORE_VERSION);
    writeKeyString("language", language);
    writeKeyString("file", source_path ? source_path : "");
    writeKeyString("text", text);
    endLine();
    return true;
}

void pscalExploreClose(bool ok) {
    if (!s_explore.out) return;
    fprintf(s_explore.out, "{\"end\":true,\"ok\":%s", ok ? "true" : "false");
    endLine();
    if (s_explore.out != stdout) fclose(s_explore.out);
    resetExplore();
    pscalExploreForgetLocals();
}

int pscalExploreOffset(int line, int column) {
    if (line < 1 || line > s_explore.line_count || column < 1) return -1;
    int at = s_explore.line_starts[line - 1] + column - 1;
    // A byte-order mark isn't counted in the first line's columns.
    if (line == 1 && strncmp(s_explore.text, "\xEF\xBB\xBF", 3) == 0) at += 3;
    return at <= s_explore.text_length ? at : -1;
}

// --- Tokens ---

void pscalExploreTokensBegin(void) {
    if (!s_explore.out) return;
    fputs("{\"tokens\":[", s_explore.out);
    s_explore.first = true;
}

void pscalExploreToken(int line, int column, int at, int length, const char *kind) {
    if (!s_explore.out || at < 0 || length < 0 || at > s_explore.text_length) return;
    if (length > s_explore.text_length - at) length = s_explore.text_length - at;
    nextItem();
    fprintf(s_explore.out, "{\"line\":%d,\"column\":%d,\"at\":%d,\"length\":%d", line, column, at, length);
    writeKeyString("kind", kind);
    fputs(",\"text\":", s_explore.out);
    writeString(s_explore.text + at, (size_t)length);
    fputc('}', s_explore.out);

    if (s_explore.token_count == s_explore.token_capacity) {
        int capacity = s_explore.token_capacity ? s_explore.token_capacity * 2 : 256;
        ExploreToken *grown = realloc(s_explore.tokens, sizeof(*grown) * (size_t)capacity);
        if (!grown) return;
        s_explore.tokens = grown;
        s_explore.token_capacity = capacity;
    }
    s_explore.tokens[s_explore.token_count++] = (ExploreToken){line, column, at, length};
}

void pscalExploreTokensEnd(void) {
    if (!s_explore.out) return;
    fputc(']', s_explore.out);
    endLine();
}

// Some parsers keep only a token's line. The first token there with the same text, in quotes or not,
// has the column.
static int columnOf(int line, const char *text, size_t length) {
    int low = 0, high = s_explore.token_count;
    while (low < high) {
        int middle = (low + high) / 2;
        if (s_explore.tokens[middle].line < line) low = middle + 1;
        else high = middle;
    }
    for (int i = low; i < s_explore.token_count && s_explore.tokens[i].line == line; i++) {
        const ExploreToken *token = &s_explore.tokens[i];
        const char *there = s_explore.text + token->at;
        size_t quote = (size_t)token->length == length + 2 && (*there == '"' || *there == '\'') ? 1 : 0;
        if ((size_t)token->length == length + 2 * quote && memcmp(there + quote, text, length) == 0) return token->column;
    }
    return 0;
}

// --- Trees ---

void pscalExploreTreeBegin(const char *stage) {
    if (!s_explore.out) return;
    fputs("{\"tree\":", s_explore.out);
    writeString(stage, strlen(stage));
    fputs(",\"nodes\":[", s_explore.out);
    s_explore.first = true;
    s_explore.depth = 0;
}

void pscalExploreNodeBegin(const char *node, const char *role, int line, int column,
                           const char *text, size_t length, const char *type) {
    if (!s_explore.out) return;
    nextItem();
    fprintf(s_explore.out, "{\"depth\":%d,\"node\":", s_explore.depth);
    writeString(node, strlen(node));
    if (role) writeKeyString("role", role);
    if (line > 0 && column <= 0 && text && length > 0) column = columnOf(line, text, length);
    writePlace(line, column);
    if (text && length > 0) {
        fputs(",\"text\":", s_explore.out);
        writeString(text, length);
    }
    if (type) writeKeyString("type", type);
    fputc('}', s_explore.out);
    s_explore.depth++;
}

void pscalExploreNodeEnd(void) {
    if (s_explore.out) s_explore.depth--;
}

void pscalExploreTreeEnd(void) {
    if (!s_explore.out) return;
    fputc(']', s_explore.out);
    endLine();
}

static void writeTree(const AST *node, const char *role) {
    if (!node || astNoRoomFor(node) || s_explore.depth >= EXPLORE_MAX_DEPTH) return;
    const Token *token = node->token;
    const char *type = node->var_type == TYPE_UNKNOWN || node->var_type == TYPE_VOID ? NULL : varTypeToString(node->var_type);
    // As it's written in the source, not as the lexer folded it.
    const char *text = token ? (token->display ? token->display : token->value) : NULL;
    pscalExploreNodeBegin(astTypeToString(node->type), role, token ? token->line : 0, token ? token->column : 0,
                          text, text ? strlen(text) : 0, type);
    writeTree(node->left, "left");
    writeTree(node->right, "right");
    writeTree(node->extra, "extra");
    // A method call's receiver is its left part and its first child.
    for (int i = astOwnLeft(node) == node->left ? 0 : 1; i < node->child_count; i++) writeTree(node->children[i], NULL);
    pscalExploreNodeEnd();
}

void pscalExploreTree(const char *stage, const AST *root) {
    if (!s_explore.out) return;
    pscalExploreTreeBegin(stage);
    writeTree(root, NULL);
    pscalExploreTreeEnd();
}

// --- Code ---

// What the disassembler prints for an instruction after its name.
static void writeOperandText(BytecodeChunk *chunk, int offset, HashTable *procedures) {
    char *printed = NULL;
    size_t size = 0;
    FILE *memory = open_memstream(&printed, &size);
    if (!memory) return;
    pscalPrintInstruction(memory, chunk, offset, procedures);
    if (fclose(memory) == 0 && printed) {
        char *start = printed + strcspn(printed, " \n");
        start += strspn(start, " \n");
        size_t length = strlen(start);
        while (length > 0 && (start[length - 1] == '\n' || start[length - 1] == ' ')) length--;
        if (length > 0) {
            fputs(",\"operands\":", s_explore.out);
            writeString(start, length);
        }
    }
    free(printed);
}

static void writeInstruction(BytecodeChunk *chunk, int offset, int length, HashTable *procedures) {
    FILE *out = s_explore.out;
    const uint8_t *code = chunk->code;
    const bool wide = code[offset] == WIDE_LOCAL && length > 2; // shown as the instruction it holds
    const OpcodeInfo *info = pscalOpcodeInfo(code[wide ? offset + 2 : offset]);
    fprintf(out, "{\"at\":%d,\"op\":\"%s\"", offset, info ? info->name : "?");
    if (chunk->lines && chunk->lines[offset] > 0) fprintf(out, ",\"line\":%d", chunk->lines[offset]);
    fputs(",\"bytes\":\"", out);
    for (int i = 0; i < length; i++) fprintf(out, "%02x", code[offset + i]);
    fputc('"', out);
    writeOperandText(chunk, offset, procedures);
    // A displacement counts from the next instruction; an address is one already.
    if (info && !wide && length == 5 && (info->operands[0] == 'j' || info->operands[0] == 'W')) {
        uint32_t word = (uint32_t)code[offset + 1] << 24 | (uint32_t)code[offset + 2] << 16 |
                        (uint32_t)code[offset + 3] << 8 | code[offset + 4];
        fprintf(out, ",\"to\":%d", info->operands[0] == 'j' ? offset + 5 + (int32_t)word : (int)word);
    }
    fputc('}', out);
}

static void writeConstant(const Value *value) {
    char *printed = NULL;
    size_t size = 0;
    FILE *memory = open_memstream(&printed, &size);
    fputs("{\"type\":", s_explore.out);
    const char *type = varTypeToString(value->type);
    writeString(type, strlen(type));
    if (memory) {
        pscalPrintConstant(memory, value);
        if (fclose(memory) == 0 && printed) {
            fputs(",\"value\":", s_explore.out);
            writeString(printed, size);
        }
        free(printed);
    }
    fputc('}', s_explore.out);
}

void pscalExploreCode(BytecodeChunk *chunk, HashTable *procedures) {
    FILE *out = s_explore.out;
    if (!out || !chunk || !chunk->code) return;

    // The chunk's own lines come from its source; a module's from another file.
    fputs("{\"code\":\"compiled\",\"files\":[{\"from\":0}", out);
    for (int i = 0; i < chunk->file_span_count; i++) {
        fprintf(out, ",{\"from\":%d", chunk->file_spans[i].start);
        if (chunk->file_spans[i].path) writeKeyString("file", chunk->file_spans[i].path);
        fputc('}', out);
    }
    fputs("],\"routines\":[", out);
    s_explore.first = true;
    for (int offset = 0; offset < chunk->count;) {
        const char *name = pscalPlainName(pscalRoutineNameAt(procedures, offset));
        if (name) {
            nextItem();
            fprintf(out, "{\"at\":%d", offset);
            writeKeyString("name", name);
            fputc('}', out);
        }
        int length = getInstructionLength(chunk, offset);
        offset += length > 0 ? length : 1;
    }
    fputs("],\"instructions\":[", out);
    s_explore.first = true;
    for (int offset = 0; offset < chunk->count;) {
        int length = getInstructionLength(chunk, offset);
        if (length <= 0) length = 1;
        if (length > chunk->count - offset) length = chunk->count - offset;
        nextItem();
        writeInstruction(chunk, offset, length, procedures);
        offset += length;
    }
    fputs("],\"constants\":[", out);
    s_explore.first = true;
    for (int i = 0; i < chunk->constants_count; i++) {
        nextItem();
        writeConstant(&chunk->constants[i]);
    }
    fputs("],\"globals\":[", out);
    s_explore.first = true;
    for (int i = 0; i < chunk->global_slot_count; i++) {
        const char *name = chunk->global_slot_names ? pscalPlainName(chunk->global_slot_names[i]) : NULL;
        nextItem();
        writeString(name ? name : "", name ? strlen(name) : 0);
    }
    fputs("],\"locals\":[", out);
    s_explore.first = true;
    for (int i = 0; i < s_locals.count; i++) {
        const ExploreLocal *local = &s_locals.all[i];
        nextItem();
        fprintf(out, "{\"routine\":%d,\"slot\":%d,\"line\":%d", local->routine, local->slot, local->line);
        writeKeyString("name", local->name);
        fputc('}', out);
    }
    fputc(']', out);
    endLine();

    // On a copy: this chunk is still what the compiler made.
    uint8_t *code = malloc((size_t)chunk->count + 1);
    int *runs = calloc((size_t)chunk->count + 1, sizeof(int));
    if (code && runs) {
        memcpy(code, chunk->code, (size_t)chunk->count);
        if (!gPscalOptDisabled) vmFusedCopy(chunk, code, runs);
        fputs("{\"code\":\"loaded\",\"fused\":[", out);
        s_explore.first = true;
        for (int offset = 0; offset < chunk->count; offset++) {
            if (runs[offset] <= 0) continue;
            const OpcodeInfo *info = pscalOpcodeInfo(code[offset]);
            nextItem();
            fprintf(out, "{\"at\":%d,\"op\":\"%s\",\"length\":%d}", offset, info ? info->name : "?", runs[offset]);
        }
        fputc(']', out);
        endLine();
    }
    free(code);
    free(runs);
}
