/* What CLike's C library needs from the VM: memory, blocks of bytes, text in arrays of char, formats, files
 * and numbers in text. clike's translate.c calls these for malloc, memcpy, sprintf and the like, and the rest
 * of C's functions are written in CLike on top of them (clike's library.c). Part of builtin.c. */

static _Thread_local int s_cError = 0; // errno: set by a function below that fails, and each thread's own as in C

/* Whether the arguments are what `kinds` says: p a pointer or NULL, v the address of a pointer variable, i a
 * whole number, f a file, t text or a char *, * anything; a '+' at the end allows more of anything. */
static bool cArguments(VM *vm, int count, const Value *args, const char *kinds, const char *who) {
    int wanted = (int)strlen(kinds);
    bool more = wanted > 0 && kinds[wanted - 1] == '+';
    if (more) wanted--;
    bool right = more ? count >= wanted : count == wanted;
    for (int i = 0; right && i < wanted; i++) {
        const Value *v = &args[i];
        VarType type = VALUE_TYPE(*v);
        switch (kinds[i]) {
            case 'p': right = type == TYPE_NIL || type == TYPE_POINTER; break;
            case 'v': right = type == TYPE_POINTER && AS_POINTER(*v) && !isPointerSentinel(PTR_BASE_TYPE_NODE(*v)) &&
                              VALUE_TYPE(*(Value *)AS_POINTER(*v)) == TYPE_POINTER; break;
            case 'i': right = IS_INTLIKE(*v) || type == TYPE_CHAR || type == TYPE_BOOLEAN; break;
            case 'f': right = type == TYPE_FILE; break;
            case 't': right = type == TYPE_NIL || type == TYPE_CHAR || isPascalStringType(type) || pascalValueIsPChar(v); break;
            default: break;
        }
    }
    if (!right) runtimeError(vm, "%s: wrong arguments.", who);
    return right;
}

static bool cIsNull(const Value *v) {
    return VALUE_TYPE(*v) == TYPE_NIL || (VALUE_TYPE(*v) == TYPE_POINTER && !AS_POINTER(*v));
}

/* ---- Memory ----
 *
 * The VM's memory has types and malloc's result has none. `T *p = malloc(n)` makes the elements for T at once.
 * malloc in a void * gives a block that only says how large it is: an array of two, the pointer to the memory
 * proper (nil as long as nobody has said what it holds) and the size. */
static AST *gCUntypedNode = NULL;
static pthread_once_t gCUntypedOnce = PTHREAD_ONCE_INIT;

static void cUntypedInit(void) {
    gCUntypedNode = newASTNode(AST_TYPE_IDENTIFIER, NULL);
    if (gCUntypedNode) gCUntypedNode->var_type = TYPE_POINTER;
}

static ArrayObj *cUntyped(const Value *p) {
    const PointerObj *po = VALUE_TYPE(*p) == TYPE_POINTER ? PSCAL_VALUE_PTR(*p, PointerObj) : NULL;
    ArrayObj *a = po && po->address ? po->retained_array : NULL;
    return a && gCUntypedNode && a->element_type_def == gCUntypedNode && a->elements ? a : NULL;
}

static Value cNewUntyped(VM *vm, long long bytes) {
    pthread_once(&gCUntypedOnce, cUntypedInit);
    int lower = 0, upper = 1;
    Value block = makeArrayND(1, &lower, &upper, TYPE_POINTER, gCUntypedNode);
    ArrayObj *a = PSCAL_VALUE_PTR(block, ArrayObj);
    if (!a || !a->elements) {
        freeValue(&block);
        runtimeError(vm, "malloc: out of memory.");
        return makeNil();
    }
    freeValue(&a->elements[0]);
    freeValue(&a->elements[1]);
    a->elements[0] = makeNil();
    a->elements[1] = makeInt64(bytes);
    pscalPointerRetainArray(a);
    Value p = makeRetainedArrayElementPointer(a->elements, NULL, a);
    freeValue(&block);
    return p;
}

/* What the pointer variable `hidden` holds now; the variable is nil again. */
static Value cTakePointer(Value *hidden) {
    Value p = makeCopyOfValue(hidden);
    pointerSetNil(hidden);
    return p;
}

static bool cAllocate(VM *vm, Value *hidden, long long bytes, long long each, const char *who) {
    VarType type;
    AST *def;
    if (!pointerBaseType(vm, hidden, &type, &def)) return false;
    return getMemBlock(vm, hidden, type, def, each > 0 ? bytes / each : 0, bytes, who);
}

/* __cl_alloc(&pointer, bytes, size of an element, 0 for none): the new memory's address. */
Value vmBuiltinCAlloc(VM *vm, int count, Value *args) {
    if (!cArguments(vm, count, args, "vii", "malloc")) return makeNil();
    Value *hidden = (Value *)AS_POINTER(args[0]);
    long long bytes = AS_INTEGER(args[1]), each = AS_INTEGER(args[2]);
    if (bytes < 0 || bytes > (1LL << 46)) { // More than any machine has
        s_cError = ENOMEM;
        return makeNil();
    }
    if (each <= 0) return cNewUntyped(vm, bytes);
    return cAllocate(vm, hidden, bytes, each, "malloc") ? cTakePointer(hidden) : makeNil();
}

/* __cl_typed(p, &pointer, size of an element): p, whose memory now holds what `pointer` points to. */
Value vmBuiltinCTyped(VM *vm, int count, Value *args) {
    if (!cArguments(vm, count, args, "*vi", "malloc")) return makeNil();
    ArrayObj *a = cUntyped(&args[0]);
    if (!a) return makeCopyOfValue(&args[0]);
    if (VALUE_TYPE(a->elements[0]) == TYPE_NIL) {
        Value *hidden = (Value *)AS_POINTER(args[1]);
        long long each = AS_INTEGER(args[2]);
        if (!cAllocate(vm, hidden, AS_INTEGER(a->elements[1]), each > 0 ? each : 1, "malloc")) return makeNil();
        a->elements[0] = cTakePointer(hidden);
    }
    return makeCopyOfValue(&a->elements[0]);
}

/* The bytes of one element of what p points at, as the VM counts them. */
static long long cElementSize(VM *vm, const Value *p) {
    PascalMoveSide side;
    if (pointerInBlock(p) && pascalMoveThrough(vm, p, 0, &side, "block") > 0) return side.elem_size;
    long long size = 0;
    Value *cell = VALUE_TYPE(*p) == TYPE_POINTER ? (Value *)AS_POINTER(*p) : NULL;
    if (!cell || isPointerSentinel(PTR_BASE_TYPE_NODE(*p)) || !computeValueSizeBytes(cell, &size)) return 0;
    return size;
}

/* Gives untyped memory the elements of `like`. False when there is none or its type isn't known either. */
static bool cTypeLike(VM *vm, ArrayObj *a, const Value *like) {
    if (cIsNull(like) || cUntyped(like) || VALUE_TYPE(*like) != TYPE_POINTER) return false;
    long long each = cElementSize(vm, like);
    if (each <= 0) return false;
    Value p = makeCopyOfValue(like);
    const PointerObj *po = PSCAL_VALUE_PTR(p, PointerObj);
    if (po && po->retained_array && !po->retained_array->is_packed && !isPointerSentinel(PTR_BASE_TYPE_NODE(p)) &&
        po->retained_array->element_type_def) {
        PTR_BASE_TYPE_NODE(p) = po->retained_array->element_type_def;
    }
    long long bytes = AS_INTEGER(a->elements[1]), count = bytes / each;
    const Value *cell = isPointerSentinel(PTR_BASE_TYPE_NODE(*like)) ? NULL : (const Value *)AS_POINTER(*like);
    VarType type = cell ? VALUE_TYPE(*cell) : TYPE_VOID;
    bool made;
    if (cell && count < 2 && type != TYPE_CHAR) { // A pointer to one variable needn't say of what type it is: the value does
        Value *one = (Value *)malloc(sizeof(Value));
        made = one && po;
        if (made) {
            *one = makeCopyOfValue(cell);
            pscalPointerDropOwners(PSCAL_VALUE_PTR(p, PointerObj));
            AS_POINTER(p) = one;
        } else {
            free(one);
            runtimeError(vm, "malloc: out of memory.");
        }
    } else if (cell && type != TYPE_RECORD && type != TYPE_ARRAY) {
        made = getMemBlock(vm, &p, type, NULL, count, bytes, "malloc");
    } else {
        made = cAllocate(vm, &p, bytes, each, "malloc");
    }
    if (made) a->elements[0] = p;
    else freeValue(&p);
    return made;
}

/* The memory a void * stands for, once it is known. */
static const Value *cMemory(const Value *p) {
    ArrayObj *a = cUntyped(p);
    return a && VALUE_TYPE(a->elements[0]) != TYPE_NIL ? &a->elements[0] : p;
}

/* __cl_free(p) */
Value vmBuiltinCFree(VM *vm, int count, Value *args) {
    if (!cArguments(vm, count, args, "p", "free")) return makeVoid();
    ArrayObj *a = cUntyped(&args[0]);
    if (!a) return vmBuiltinPascalFreeMem(vm, 1, args);
    if (VALUE_TYPE(a->elements[0]) != TYPE_NIL) {
        vmBuiltinPascalFreeMem(vm, 1, &a->elements[0]);
        freeValue(&a->elements[0]);
        a->elements[0] = makeNil();
    }
    return makeVoid();
}

/* __cl_realloc(&pointer, bytes, size of an element, old): memory of the new size with what fits of the old. */
Value vmBuiltinCRealloc(VM *vm, int count, Value *args) {
    if (!cArguments(vm, count, args, "viip", "realloc")) return makeNil();
    Value *hidden = (Value *)AS_POINTER(args[0]);
    long long bytes = AS_INTEGER(args[1]), each = AS_INTEGER(args[2]);
    const Value *old = cMemory(&args[3]);
    if (bytes < 0 || bytes > (1LL << 46)) {
        s_cError = ENOMEM;
        return makeNil();
    }
    if (cIsNull(old) || cUntyped(old)) return vmBuiltinCAlloc(vm, 3, args);
    if (bytes == 0) {
        vmBuiltinCFree(vm, 1, &args[3]);
        return makeNil();
    }
    if (each <= 0) { // Into a void *: memory of the kind it was
        Value block = cNewUntyped(vm, bytes);
        ArrayObj *a = cUntyped(&block);
        if (a && cTypeLike(vm, a, old)) {
            Value from = makeCopyOfValue(old);
            moveMemOver(vm, &from, &a->elements[0]);
            freeValue(&from);
        }
        return block;
    }
    Value from = makeCopyOfValue(old);
    bool made = cAllocate(vm, hidden, bytes, each, "realloc");
    if (made) moveMemOver(vm, &from, hidden);
    freeValue(&from);
    return made ? cTakePointer(hidden) : makeNil();
}

/* C's count of bytes as the VM's, whose elements can be larger or smaller. `c_size` is C's sizeof one. */
static long long cScaled(VM *vm, const Value *p, long long bytes, long long c_size) {
    long long each = cElementSize(vm, p);
    return each > 0 && c_size > 0 && each != c_size && bytes % c_size == 0 ? bytes / c_size * each : bytes;
}

static bool cChars(const Value *p, PascalPCharView *view) {
    return VALUE_TYPE(*p) == TYPE_POINTER && pascalPCharOpen(p, view);
}

static bool cPastEnd(VM *vm, const char *who, const PascalPCharView *view) {
    runtimeError(vm, "%s goes past the end of an array of char (%lld from there on).", who, view->limit - view->pos);
    return false;
}

/* n characters of a view, #0 included, in memory of their own; NULL after an error. */
static unsigned char *cReadChars(VM *vm, const PascalPCharView *from, long long n, const char *who) {
    unsigned char *copy = (unsigned char *)malloc(n > 0 ? (size_t)n : 1);
    if (!copy) runtimeError(vm, "%s: out of memory.", who);
    for (long long i = 0; copy && i < n; i++) {
        if (pascalPCharGet(from, i, &copy[i])) continue;
        cPastEnd(vm, who, from);
        free(copy);
        copy = NULL;
    }
    return copy;
}

/* __cl_memcpy(to, from, bytes, C's size of to's elements, of from's) */
Value vmBuiltinCMemcpy(VM *vm, int count, Value *args) {
    if (!cArguments(vm, count, args, "ppiii", "memcpy")) return makeNil();
    long long bytes = AS_INTEGER(args[2]);
    if (bytes <= 0) return makeCopyOfValue(&args[0]);
    ArrayObj *a = cUntyped(&args[0]);
    if (a && VALUE_TYPE(a->elements[0]) == TYPE_NIL) cTypeLike(vm, a, cMemory(&args[1]));
    const Value *to = cMemory(&args[0]), *from = cMemory(&args[1]);
    if (cIsNull(to) || cIsNull(from)) {
        runtimeError(vm, "memcpy: a pointer is NULL.");
        return makeNil();
    }
    PascalPCharView in, out;
    if (cChars(to, &out) && cChars(from, &in)) {
        unsigned char *copy = cReadChars(vm, &in, bytes, "memcpy");
        for (long long i = 0; copy && i < bytes; i++) {
            if (!pascalPCharSet(&out, i, copy[i]) && !cPastEnd(vm, "memcpy", &out)) break;
        }
        free(copy);
        return makeCopyOfValue(&args[0]);
    }
    long long size = AS_INTEGER(args[3]);
    Value call[5] = {*from, makeNil(), *to, makeNil(), makeInt64(cScaled(vm, to, bytes, size > 0 ? size : AS_INTEGER(args[4])))};
    vmBuiltinPascalMove(vm, 5, call);
    return makeCopyOfValue(&args[0]);
}

/* __cl_memset(block, byte, bytes, C's size of an element) */
Value vmBuiltinCMemset(VM *vm, int count, Value *args) {
    if (!cArguments(vm, count, args, "piii", "memset")) return makeNil();
    unsigned char byte = (unsigned char)AS_INTEGER(args[1]);
    long long bytes = AS_INTEGER(args[2]);
    if (bytes <= 0) return makeCopyOfValue(&args[0]);
    const Value *to = cMemory(&args[0]);
    if (cIsNull(to)) {
        runtimeError(vm, "memset: the pointer is NULL.");
        return makeNil();
    }
    if (cUntyped(to)) { // Zero already, whatever it will hold
        if (byte != 0) runtimeError(vm, "memset: this memory has no type yet; give it to a pointer of its type first.");
        return makeCopyOfValue(&args[0]);
    }
    PascalPCharView out;
    if (cChars(to, &out)) {
        for (long long i = 0; i < bytes; i++) {
            if (!pascalPCharSet(&out, i, byte) && !cPastEnd(vm, "memset", &out)) break;
        }
        return makeCopyOfValue(&args[0]);
    }
    Value call[4] = {*to, makeNil(), makeInt64(cScaled(vm, to, bytes, AS_INTEGER(args[3]))), makeInt(byte)};
    vmBuiltinPascalFillChar(vm, 4, call);
    return makeCopyOfValue(&args[0]);
}

/* __cl_memcmp(a, b, bytes, C's size of a's elements, of b's) */
Value vmBuiltinCMemcmp(VM *vm, int count, Value *args) {
    if (!cArguments(vm, count, args, "ppiii", "memcmp")) return makeInt(0);
    long long bytes = AS_INTEGER(args[2]);
    if (bytes <= 0) return makeInt(0);
    const Value *a = cMemory(&args[0]), *b = cMemory(&args[1]);
    if (cIsNull(a) || cIsNull(b)) {
        runtimeError(vm, "memcmp: a pointer is NULL.");
        return makeInt(0);
    }
    PascalPCharView x, y;
    if (cChars(a, &x) && cChars(b, &y)) {
        for (long long i = 0; i < bytes; i++) {
            unsigned char p, q;
            if (!pascalPCharGet(&x, i, &p)) return cPastEnd(vm, "memcmp", &x), makeInt(0);
            if (!pascalPCharGet(&y, i, &q)) return cPastEnd(vm, "memcmp", &y), makeInt(0);
            if (p != q) return makeInt(p < q ? -1 : 1);
        }
        return makeInt(0);
    }
    Value call[5] = {*a, makeNil(), *b, makeNil(), makeInt64(cScaled(vm, a, bytes, AS_INTEGER(args[3])))};
    Value order = vmBuiltinPascalCompareByte(vm, 5, call);
    return makeInt((int)AS_INTEGER(order));
}

/* A pointer `steps` elements after p. */
static Value cStep(const Value *p, long long steps) {
    Value next = makeCopyOfValue(p);
    PointerObj *po = VALUE_TYPE(next) == TYPE_POINTER ? PSCAL_VALUE_PTR(next, PointerObj) : NULL;
    if (!po || !po->address) return next;
    if (po->base_type_node == STRING_CHAR_PTR_SENTINEL) po->string_index += (size_t)steps;
    else if (po->base_type_node == BYTE_ARRAY_PTR_SENTINEL) po->address = (Value *)((uint8_t *)po->address + steps * pascalPointerStepBytes(po));
    else po->address += steps;
    return next;
}

/* How many of the VM's elements make one of `size` bytes: a row of a table is several. */
static long long cStride(VM *vm, const Value *p, long long size) {
    long long each = cElementSize(vm, p);
    return each > 0 && size / each > 1 ? size / each : 1;
}

/* __cl_element(base, index, size): the address of an element of the array that qsort or bsearch works on. */
Value vmBuiltinCElement(VM *vm, int count, Value *args) {
    if (!cArguments(vm, count, args, "pii", "qsort")) return makeNil();
    const Value *base = cMemory(&args[0]);
    return cStep(base, AS_INTEGER(args[1]) * cStride(vm, base, AS_INTEGER(args[2])));
}

/* __cl_permute(base, order, count, size): element i becomes the one that order[i] points at. */
Value vmBuiltinCPermute(VM *vm, int count, Value *args) {
    if (!cArguments(vm, count, args, "ppii", "qsort")) return makeVoid();
    const Value *base = cMemory(&args[0]);
    const PointerObj *order = VALUE_TYPE(args[1]) == TYPE_POINTER ? PSCAL_VALUE_PTR(args[1], PointerObj) : NULL;
    long long total = 0, n = AS_INTEGER(args[2]), stride = cStride(vm, base, AS_INTEGER(args[3]));
    long long at = order && order->retained_array ? pscalPointerElement(order, &total) : -1;
    if (at < 0 || n < 0 || n > total - at || !pointerInBlock(base)) {
        runtimeError(vm, "qsort: this is not an array of %lld elements.", n);
        return makeVoid();
    }
    PascalMoveSide side;
    if (pascalMoveThrough(vm, base, 0, &side, "array") <= 0) return makeVoid();
    if (n * stride > side.avail) {
        runtimeError(vm, "qsort: the array has only %lld elements.", side.avail / stride);
        return makeVoid();
    }
    Value *sorted = (Value *)calloc((size_t)(n * stride) + 1, sizeof(Value));
    if (!sorted) {
        runtimeError(vm, "qsort: out of memory.");
        return makeVoid();
    }
    bool bytes = side.packed || side.is_string;
    long long made = 0;
    for (long long i = 0; i < n; i++) {
        PascalMoveSide from;
        if (pascalMoveThrough(vm, &order->retained_array->elements[at + i], 0, &from, "element") <= 0) break;
        for (long long k = 0; k < stride; k++, made++) {
            unsigned char byte = 0;
            if (bytes) pascalMoveGetByte(&from, k, &byte);
            sorted[made] = bytes ? makeInt(byte) : makeCopyOfValue(&from.arr->elements[from.start + k]);
        }
    }
    for (long long i = 0; i < made; i++) {
        if (side.is_string) side.text->buffer[side.start + i] = (char)AS_INTEGER(sorted[i]);
        else if (side.packed) side.arr->raw[side.start + i] = (uint8_t)AS_INTEGER(sorted[i]);
        else vmAssignCell(vm, &side.arr->elements[side.start + i], &sorted[i]);
        freeValue(&sorted[i]);
    }
    free(sorted);
    return makeVoid();
}

/* ---- Text in arrays of char ---- */

static long long cLength(const PascalPCharView *v, long long most) {
    unsigned char c;
    long long n = 0;
    while ((most < 0 || n < most) && pascalPCharGet(v, n, &c) && c != 0) n++;
    return n;
}

static int cFolded(unsigned char c, bool fold) {
    return fold && c >= 'A' && c <= 'Z' ? c + 32 : c;
}

/* __cl_text(what, a, b, n): what is l strlen, c strcpy, n strncpy, a strcat, A strncat, k strcmp, K strncmp,
 * i strcasecmp, I strncasecmp, h strchr, H strrchr, s strstr, p strspn, P strcspn. The searches give the
 * place, -1 for none, and strchr takes its character in n. */
Value vmBuiltinCText(VM *vm, int count, Value *args) {
    if (!cArguments(vm, count, args, "ippi", "a string function")) return makeInt64(0);
    int what = (int)AS_INTEGER(args[0]);
    long long limit = AS_INTEGER(args[3]);
    const Value *p = cMemory(&args[1]), *q = cMemory(&args[2]);
    PascalPCharView a, b;
    memset(&b, 0, sizeof(b));
    bool one = what == 'l' || what == 'h' || what == 'H';
    if (cIsNull(p) || (!one && cIsNull(q))) {
        runtimeError(vm, "A string function was given NULL.");
        return makeInt64(0);
    }
    if (!pascalPCharArg(vm, p, &a, "A string function") || (!one && !pascalPCharArg(vm, q, &b, "A string function"))) return makeInt64(0);
    unsigned char x, y;
    switch (what) {
        case 'l': return makeInt64(cLength(&a, -1));
        case 'c': case 'n': case 'a': case 'A': {
            long long at = what == 'c' || what == 'n' ? 0 : cLength(&a, -1);
            long long n = cLength(&b, what == 'n' || what == 'A' ? limit : -1);
            const char *who = what == 'c' ? "strcpy" : what == 'n' ? "strncpy" : what == 'a' ? "strcat" : "strncat";
            unsigned char *text = cReadChars(vm, &b, n, who);
            if (!text) return makeInt64(0);
            for (long long i = 0; i < n; i++) {
                if (!pascalPCharSet(&a, at + i, text[i]) && !cPastEnd(vm, who, &a)) break;
            }
            free(text);
            long long last = what == 'n' ? limit : n + 1; // strncpy fills up with zeros, and has none when there is no room
            for (long long i = n; i < last && !vm->runtime_error_raised; i++) {
                if (!pascalPCharSet(&a, at + i, 0) && !cPastEnd(vm, who, &a)) break;
            }
            return makeInt64(at + n);
        }
        case 'k': case 'K': case 'i': case 'I': {
            bool fold = what == 'i' || what == 'I';
            long long most = what == 'K' || what == 'I' ? limit : LLONG_MAX;
            for (long long i = 0; i < most; i++) {
                if (!pascalPCharGet(&a, i, &x)) x = 0;
                if (!pascalPCharGet(&b, i, &y)) y = 0;
                int order = cFolded(x, fold) - cFolded(y, fold);
                if (order != 0) return makeInt64(order);
                if (x == 0) break;
            }
            return makeInt64(0);
        }
        case 'h': case 'H': {
            long long n = cLength(&a, -1), found = -1;
            for (long long i = 0; i <= n && (what == 'H' || found < 0); i++) {
                if (!pascalPCharGet(&a, i, &x)) x = 0;
                if (x == (unsigned char)limit) found = i;
            }
            return makeInt64(found);
        }
        case 's': {
            char *all = pascalPCharToCString(vm, p), *part = pascalPCharToCString(vm, q);
            const char *found = all && part ? strstr(all, part) : NULL;
            long long at = found ? found - all : -1;
            free(all);
            free(part);
            return makeInt64(at);
        }
        case 'p': case 'P': {
            bool set[256] = {false};
            for (long long i = 0; pascalPCharGet(&b, i, &y) && y != 0; i++) set[y] = true;
            long long n = 0;
            while (pascalPCharGet(&a, n, &x) && x != 0 && set[x] == (what == 'p')) n++;
            return makeInt64(n);
        }
        default: return makeInt64(0);
    }
}

/* __cl_sprintf(to, size, format, ...): sprintf, and with a size of 0 or more snprintf. */
Value vmBuiltinCSprintf(VM *vm, int count, Value *args) {
    if (!cArguments(vm, count, args, "pit+", "sprintf")) return makeInt(0);
    long long size = AS_INTEGER(args[1]);
    char *owned = NULL, *text = NULL, letter[2] = {0, 0};
    size_t length = 0;
    if (VALUE_TYPE(args[2]) == TYPE_CHAR) letter[0] = (char)AS_CHAR(args[2]);
    const char *format = letter[0] ? letter : builtinFormatText(vm, &args[2], &owned);
    FILE *out = format ? open_memstream(&text, &length) : NULL;
    if (!out) {
        free(owned);
        runtimeError(vm, "sprintf: %s.", format ? "out of memory" : "the format is NULL");
        return makeInt(0);
    }
    vmPrintfTo(vm, out, format, args + 3, count - 3, false);
    fclose(out);
    free(owned);
    const Value *to = cMemory(&args[0]);
    PascalPCharView view;
    if (size != 0 && pascalPCharArg(vm, to, &view, "sprintf")) {
        long long n = size > 0 && (long long)length > size - 1 ? size - 1 : (long long)length;
        pascalPCharWrite(vm, &view, 0, text, n, size < 0 ? "sprintf" : "snprintf");
    }
    free(text);
    return makeInt((int)length);
}

/* ---- Files ---- */

static FILE *cStream(const Value *v) {
    return VALUE_TYPE(*v) == TYPE_FILE && PSCAL_VALUE_PTR(*v, FileObj) ? AS_FILE(*v) : NULL;
}

static Value cClosedFile(void) {
    Value v = makeVoid();
    SET_VALUE_TYPE(&v, TYPE_FILE);
    pscalFileEnsureObj(&v);
    return v;
}

/* __cl_fopen(path, mode): a file, or NULL's: one that is not open. */
Value vmBuiltinCFopen(VM *vm, int count, Value *args) {
    char path_letter[5], mode_letter[5];
    const char *path = count == 2 ? valueText(&args[0], path_letter) : NULL;
    const char *mode = count == 2 ? valueText(&args[1], mode_letter) : NULL;
    if (!path || !mode) {
        runtimeError(vm, "fopen expects (path, mode).");
        return cClosedFile();
    }
    Value v = cClosedFile();
    errno = 0;
    FILE *f = vmOpenFile(vm, path, mode);
    if (!f) {
        s_cError = errno ? errno : EINVAL;
        return v;
    }
    AS_FILE(v) = f;
    FILE_FILENAME(v) = strdup(path);
    return v;
}

/* __cl_file(what, file, a, b): o whether it is open, n one that isn't, c fclose, g fgetc, u ungetc(a),
 * s fseek(a, b), t ftell, e feof, r ferror, l clearerr. */
Value vmBuiltinCFile(VM *vm, int count, Value *args) {
    if (count < 2 || !IS_INTLIKE(args[0]) || (count > 2 && !cArguments(vm, count, args, "i*ii", "a file function"))) {
        if (count < 2 || !IS_INTLIKE(args[0])) runtimeError(vm, "a file function: wrong arguments.");
        return makeInt(0);
    }
    int what = (int)AS_INTEGER(args[0]);
    if (what == 'n') return cClosedFile();
    FILE *f = cStream(&args[1]);
    if (what == 'o') return makeBoolean(f != NULL);
    if (!f) {
        runtimeError(vm, "A file function was given a file that is not open.");
        return makeInt(-1);
    }
    long long a = count > 2 ? AS_INTEGER(args[2]) : 0, b = count > 3 ? AS_INTEGER(args[3]) : 0;
    long long result = 0;
    errno = 0;
    switch (what) {
        case 'c': {
            bool failed = fflush(vmOutputStream(f)) != 0 || ferror(f);
            vmMaybeCloseFileValue(vm, &args[1]);
            return makeInt(failed ? -1 : 0);
        }
        case 'g': result = vmInputGetc(vm, f); break;
        case 'u': result = ungetc((int)a, f); break;
        case 's': result = b >= 0 && b <= 2 ? fseeko(f, (off_t)a, b == 0 ? SEEK_SET : b == 1 ? SEEK_CUR : SEEK_END) : -1; break;
        case 't': return makeInt64((long long)ftello(f));
        case 'e': return makeInt(feof(f) != 0);
        case 'r': return makeInt(ferror(f) != 0);
        case 'l': clearerr(f); break;
        default: break;
    }
    if (result == -1 && errno) s_cError = errno;
    return makeInt((int)result);
}

/* __cl_fgets(to, size, file): the characters read, up to and with a line's end; -1 at the end of the file. */
Value vmBuiltinCFgets(VM *vm, int count, Value *args) {
    if (!cArguments(vm, count, args, "pif", "fgets")) return makeInt64(-1);
    FILE *f = cStream(&args[2]);
    PascalPCharView view;
    if (!f) {
        runtimeError(vm, "fgets was given a file that is not open.");
        return makeInt64(-1);
    }
    if (!pascalPCharArg(vm, cMemory(&args[0]), &view, "fgets")) return makeInt64(-1);
    long long room = AS_INTEGER(args[1]) - 1, n = 0;
    int c = 0;
    if (f == stdin) {
        fflush(stdout);
    }
    while (n < room && c != '\n' && (c = vmInputGetc(vm, f)) != EOF) {
        if (!pascalPCharSet(&view, n, (unsigned char)c)) {
            cPastEnd(vm, "fgets", &view);
            return makeInt64(-1);
        }
        n++;
    }
    if (n == 0 && c == EOF) return makeInt64(-1);
    if (!pascalPCharSet(&view, n, 0)) cPastEnd(vm, "fgets", &view);
    return makeInt64(n);
}

/* fread and fwrite: (block, C's size of an item, items, file, C's size of the block's elements). An element
 * takes the bytes in the file that C gives it. */
static Value cBlockFile(VM *vm, int count, Value *args, bool reads) {
    const char *who = reads ? "fread" : "fwrite";
    if (!cArguments(vm, count, args, "piifi", who)) return makeInt64(0);
    long long size = AS_INTEGER(args[1]), items = AS_INTEGER(args[2]), c_each = AS_INTEGER(args[4]);
    FILE *f = cStream(&args[3]);
    const Value *block = cMemory(&args[0]);
    if (!f || cIsNull(block)) {
        runtimeError(vm, "%s was given %s.", who, f ? "NULL" : "a file that is not open");
        return makeInt64(0);
    }
    if (size <= 0 || items <= 0) return makeInt64(0);
    if (size > (1LL << 40) / items) {
        runtimeError(vm, "%s: too many bytes.", who);
        return makeInt64(0);
    }
    long long total = size * items, each = cElementSize(vm, block);
    if (c_each <= 0) c_each = each;
    if (each <= 0 || each > c_each) each = c_each;
    PascalPCharView chars;
    bool text = cChars(block, &chars);
    int lower = 0, upper = (int)(total - 1);
    Value bytes = total <= INT_MAX ? makeArrayND(1, &lower, &upper, TYPE_BYTE, NULL) : makeVoid();
    ArrayObj *a = VALUE_TYPE(bytes) == TYPE_ARRAY ? PSCAL_VALUE_PTR(bytes, ArrayObj) : NULL;
    if (!a || !a->is_packed || !a->raw) {
        freeValue(&bytes);
        runtimeError(vm, "%s: out of memory.", who);
        return makeInt64(0);
    }
    pscalPointerRetainArray(a);
    Value start = makeRetainedArrayElementPointer(a->raw, BYTE_ARRAY_PTR_SENTINEL, a);
    long long done = 0;
    if (reads) {
        if (f == stdin) fflush(stdout);
        done = (long long)vmReadFile(vm, a->raw, 1, (size_t)total, f);
    }
    long long elements = (reads ? done : total) / (c_each > 0 ? c_each : 1);
    if (text) {
        for (long long i = 0; i < (reads ? done : total); i++) {
            if (reads ? !pascalPCharSet(&chars, i, a->raw[i]) : !pascalPCharGet(&chars, i, &a->raw[i])) {
                cPastEnd(vm, who, &chars);
                break;
            }
        }
    } else if (each == c_each) {
        Value whole = makeInt64(elements * each);
        Value in[5] = {start, makeNil(), *block, makeNil(), whole}, out[5] = {*block, makeNil(), start, makeNil(), whole};
        if (elements > 0) vmBuiltinPascalMove(vm, 5, reads ? in : out);
    } else {
        for (long long i = 0; i < elements && !vm->runtime_error_raised; i++) {
            Value one = cStep(block, i), place = cStep(&start, i * c_each);
            Value in[5] = {place, makeNil(), one, makeNil(), makeInt64(each)}, out[5] = {one, makeNil(), place, makeNil(), makeInt64(each)};
            vmBuiltinPascalMove(vm, 5, reads ? in : out);
            freeValue(&one);
            freeValue(&place);
        }
    }
    if (!reads && !vm->runtime_error_raised) {
        FILE *stream = vmOutputStream(f);
        done = (long long)fwrite(a->raw, 1, (size_t)total, stream);
    }
    freeValue(&start);
    freeValue(&bytes);
    return makeInt64(done / size);
}

Value vmBuiltinCFread(VM *vm, int count, Value *args) {
    return cBlockFile(vm, count, args, true);
}

Value vmBuiltinCFwrite(VM *vm, int count, Value *args) {
    return cBlockFile(vm, count, args, false);
}

/* ---- Numbers in text ---- */

/* __cl_number(text, base, what): v strtol's value, u strtoul's, e how many characters it is, r the same for a real. */
Value vmBuiltinCNumber(VM *vm, int count, Value *args) {
    if (!cArguments(vm, count, args, "tii", "strtol")) return makeInt64(0);
    char *text = pascalPCharSourceText(vm, cMemory(&args[0])), *end = text;
    int base = (int)AS_INTEGER(args[1]), what = (int)AS_INTEGER(args[2]);
    if (!text) return makeInt64(0);
    if (base != 0 && (base < 2 || base > 36)) base = 10;
    errno = 0;
    long long value = 0;
    if (what == 'u') value = (long long)strtoull(text, &end, base);
    else if (what == 'r') (void)strtod(text, &end);
    else value = strtoll(text, &end, base);
    if (errno) s_cError = errno;
    if (what == 'e' || what == 'r') value = end - text;
    free(text);
    return makeInt64(value);
}

/* __cl_real(text): strtod's value. */
Value vmBuiltinCReal(VM *vm, int count, Value *args) {
    if (!cArguments(vm, count, args, "t", "strtod")) return makeDouble(0);
    char *text = pascalPCharSourceText(vm, cMemory(&args[0]));
    if (!text) return makeDouble(0);
    errno = 0;
    double value = strtod(text, NULL);
    if (errno) s_cError = errno;
    free(text);
    return makeDouble(value);
}

/* __cl_math(what, x, y): a fabs, m fmod, h hypot, l log, 2 log2, e exp2, c cbrt, s copysign, n fmin, x fmax. */
Value vmBuiltinCMath(VM *vm, int count, Value *args) {
    if (count != 3 || !IS_INTLIKE(args[0]) || !(isRealType(VALUE_TYPE(args[1])) || IS_INTLIKE(args[1])) ||
        !(isRealType(VALUE_TYPE(args[2])) || IS_INTLIKE(args[2]))) {
        runtimeError(vm, "a function of math.h: wrong arguments.");
        return makeDouble(0);
    }
    double x = isRealType(VALUE_TYPE(args[1])) ? (double)AS_REAL(args[1]) : (double)AS_INTEGER(args[1]);
    double y = isRealType(VALUE_TYPE(args[2])) ? (double)AS_REAL(args[2]) : (double)AS_INTEGER(args[2]);
    switch (AS_INTEGER(args[0])) {
        case 'a': return makeDouble(fabs(x));
        case 'm': return makeDouble(fmod(x, y));
        case 'h': return makeDouble(hypot(x, y));
        case 'l': return makeDouble(log(x));
        case '2': return makeDouble(log2(x));
        case 'e': return makeDouble(exp2(x));
        case 'c': return makeDouble(cbrt(x));
        case 's': return makeDouble(copysign(x, y));
        case 'n': return makeDouble(fmin(x, y));
        case 'x': return makeDouble(fmax(x, y));
        default: return makeDouble(0);
    }
}

/* __cl_clock(what): t the seconds since 1970, c the microseconds of the processor's time. */
Value vmBuiltinCClock(VM *vm, int count, Value *args) {
    if (!cArguments(vm, count, args, "i", "time")) return makeInt64(0);
    if (AS_INTEGER(args[0]) == 't') return makeInt64((long long)time(NULL));
    return makeInt64((long long)((double)clock() * 1e6 / (double)CLOCKS_PER_SEC));
}

/* __cl_errno(): errno. __cl_errno(n) sets it, for errno = n. */
Value vmBuiltinCErrno(VM *vm, int count, Value *args) {
    if (!cArguments(vm, count, args, count ? "i" : "", "errno")) return makeInt(0);
    if (count) s_cError = (int)AS_INTEGER(args[0]);
    return makeInt(s_cError);
}

/* ---- scanf ---- */

// Where scanf reads: a file, or a text.
typedef struct {
    VM *vm;
    FILE *file;
    const char *text;
    long long read;
} CSource;

static int cNext(CSource *s) {
    int c = s->file ? vmInputGetc(s->vm, s->file) : *s->text ? (unsigned char)*s->text++ : EOF;
    if (c != EOF) s->read++;
    return c;
}

static void cBack(CSource *s, int c) {
    if (c == EOF) return;
    s->read--;
    if (s->file) ungetc(c, s->file);
    else s->text--;
}

static bool cIsBlank(int c) {
    return c == ' ' || (c >= '\t' && c <= '\r');
}

static void cStoreNumber(VM *vm, const Value *target, bool real, long long whole, double value) {
    if (VALUE_TYPE(*target) != TYPE_POINTER || !AS_POINTER(*target)) {
        runtimeError(vm, "scanf: an argument is not the address of a variable.");
        return;
    }
    if (PTR_BASE_TYPE_NODE(*target) == BYTE_ARRAY_PTR_SENTINEL) {
        *(uint8_t *)AS_POINTER(*target) = (uint8_t)(real ? (long long)value : whole);
        return;
    }
    if (isPointerSentinel(PTR_BASE_TYPE_NODE(*target))) {
        runtimeError(vm, "scanf: a number cannot be read into text.");
        return;
    }
    Value *cell = (Value *)AS_POINTER(*target);
    switch (VALUE_TYPE(*cell)) {
        case TYPE_FLOAT: SET_REAL_VALUE(cell, (float)(real ? value : (double)whole)); break;
        case TYPE_DOUBLE: case TYPE_LONG_DOUBLE: SET_REAL_VALUE(cell, real ? value : (double)whole); break;
        case TYPE_CHAR: case TYPE_BYTE: case TYPE_UINT8: SET_INT_VALUE(cell, (uint8_t)whole); break;
        case TYPE_INT8: SET_INT_VALUE(cell, (int8_t)whole); break;
        case TYPE_INT16: SET_INT_VALUE(cell, (int16_t)whole); break;
        case TYPE_WORD: case TYPE_UINT16: SET_INT_VALUE(cell, (uint16_t)whole); break;
        case TYPE_INT32: SET_INT_VALUE(cell, (int32_t)whole); break;
        case TYPE_UINT32: SET_INT_VALUE(cell, (uint32_t)whole); break;
        case TYPE_BOOLEAN: SET_INT_VALUE(cell, whole != 0); break;
        case TYPE_INT64: case TYPE_UINT64: SET_INT_VALUE(cell, whole); break;
        default: runtimeError(vm, "scanf: a number cannot be read into a %s.", varTypeToString(VALUE_TYPE(*cell))); break;
    }
}

// The characters of a number, as long as they can be one. Returns how many.
static int cNumberText(CSource *s, char *out, int room, int width, int base, bool real) {
    int n = 0, c = cNext(s), digits = 0;
    if (width <= 0 || width > room - 1) width = room - 1;
#define KEEP() (out[n++] = (char)c, c = n < width ? cNext(s) : -2)
    if (c == '+' || c == '-') KEEP();
    if (!real && c == '0' && (base == 0 || base == 16)) {
        KEEP();
        digits++;
        if (c == 'x' || c == 'X') {
            KEEP();
            base = 16;
            digits = 0;
        } else if (base == 0) {
            base = 8;
        }
    }
    if (base == 0) base = 10;
    if (real && (c == 'i' || c == 'I' || c == 'n' || c == 'N')) { // inf, nan
        while (n < 9 && ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'))) KEEP();
        digits = 1;
    } else {
        bool point = false, power = false;
        while (c >= 0) {
            int value = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'z' ? c - 'a' + 10 : c >= 'A' && c <= 'Z' ? c - 'A' + 10 : 99;
            if (value < (real ? 10 : base)) digits++;
            else if (real && c == '.' && !point && !power) point = true;
            else if (real && (c == 'e' || c == 'E') && digits > 0 && !power) {
                power = true;
                KEEP();
                if (c != '+' && c != '-') continue;
            } else break;
            KEEP();
        }
    }
#undef KEEP
    if (c != -2) cBack(s, c);
    out[n] = 0;
    return digits > 0 ? n : 0;
}

/* __cl_scan(source, format, &x, ...): sscanf for a text, fscanf for a file, scanf for nil. */
Value vmBuiltinCScan(VM *vm, int count, Value *args) {
    if (!cArguments(vm, count, args, "*t+", "scanf")) return makeInt(-1);
    CSource from = {vm, NULL, NULL, 0};
    char *text = NULL;
    if (VALUE_TYPE(args[0]) == TYPE_NIL) {
        from.file = stdin;
    } else if (VALUE_TYPE(args[0]) == TYPE_FILE) {
        from.file = cStream(&args[0]);
        if (!from.file) runtimeError(vm, "fscanf was given a file that is not open.");
    } else {
        from.text = text = pascalPCharSourceText(vm, cMemory(&args[0]));
    }
    char *format = from.file || from.text ? pascalPCharSourceText(vm, &args[1]) : NULL;
    if (!format) {
        free(text);
        return makeInt(-1);
    }
    if (from.file == stdin) fflush(stdout);
    int stored = 0, next = 2, c = 0;
    bool ended = false, converted = false;
    for (const unsigned char *f = (const unsigned char *)format; *f && !ended && !vm->runtime_error_raised; f++) {
        if (cIsBlank(*f)) {
            while (cIsBlank(c = cNext(&from))) {}
            cBack(&from, c);
            continue;
        }
        if (*f != '%' || f[1] == '%') {
            if (*f == '%') {
                f++;
                while (cIsBlank(c = cNext(&from))) {}
            } else {
                c = cNext(&from);
            }
            if (c == *f) continue;
            cBack(&from, c);
            ended = true;
            break;
        }
        f++;
        bool skip = *f == '*';
        if (skip) f++;
        int width = 0;
        while (*f >= '0' && *f <= '9') {
            if (width < 100000000) width = width * 10 + (*f - '0');
            f++;
        }
        while (*f && strchr("hlLjzt", *f)) f++;
        char kind = (char)*f;
        const Value *target = skip ? NULL : next < count ? cMemory(&args[next++]) : NULL;
        if (!skip && !target) {
            runtimeError(vm, "scanf: there are more conversions than variables.");
            break;
        }
        if (kind == 'n') {
            if (target) cStoreNumber(vm, target, false, from.read, 0);
            continue;
        }
        bool set[256] = {false};
        if (kind == '[') {
            const unsigned char *p = f + 1;
            bool without = *p == '^';
            if (without) p++;
            const unsigned char *first = p;
            for (; *p && (*p != ']' || p == first); p++) {
                if (p[1] == '-' && p[2] && p[2] != ']') {
                    for (int k = *p; k <= p[2]; k++) set[k] = true;
                    p += 2;
                } else {
                    set[*p] = true;
                }
            }
            if (!*p) {
                runtimeError(vm, "scanf: a [ in the format has no ].");
                break;
            }
            for (int k = 0; k < 256; k++) set[k] = set[k] != without;
            f = p;
        } else if (kind != 'c') {
            while (cIsBlank(c = cNext(&from))) {}
            cBack(&from, c);
            for (int k = 1; k < 256; k++) set[k] = !cIsBlank(k);
        }
        c = cNext(&from);
        cBack(&from, c);
        if (c == EOF) {
            if (!converted) stored = -1;
            break;
        }
        if (kind == 'c' || kind == 's' || kind == '[') {
            PascalPCharView view;
            if (target && !pascalPCharArg(vm, target, &view, "scanf")) break;
            long long most = width > 0 ? width : kind == 'c' ? 1 : LLONG_MAX, n = 0;
            while (n < most && (c = cNext(&from)) != EOF) {
                if (kind != 'c' && !set[c]) {
                    cBack(&from, c);
                    break;
                }
                if (target && !pascalPCharSet(&view, n, (unsigned char)c)) {
                    cPastEnd(vm, "scanf", &view);
                    break;
                }
                n++;
            }
            if (n == 0 || (kind == 'c' && n < most)) {
                ended = true;
                break;
            }
            if (target && kind != 'c' && !pascalPCharSet(&view, n, 0)) cPastEnd(vm, "scanf", &view);
        } else {
            char number[512];
            bool real = strchr("aAeEfFgG", kind) != NULL;
            int base = kind == 'd' || kind == 'u' ? 10 : kind == 'x' || kind == 'X' || kind == 'p' ? 16 : kind == 'o' ? 8 : 0;
            if (!kind || !strchr("diuoxXpaAeEfFgG", kind)) {
                runtimeError(vm, "scanf: %%%c is not a conversion.", kind ? kind : ' ');
                break;
            }
            if (cNumberText(&from, number, (int)sizeof(number), width, base, real) == 0) {
                ended = true;
                break;
            }
            if (target && real) cStoreNumber(vm, target, true, 0, strtod(number, NULL));
            else if (target && strchr("di", kind)) cStoreNumber(vm, target, false, strtoll(number, NULL, base), 0);
            else if (target) cStoreNumber(vm, target, false, (long long)strtoull(number, NULL, base), 0);
        }
        converted = true;
        if (target) stored++;
    }
    free(format);
    free(text);
    return makeInt(stored);
}
