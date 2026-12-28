/* Integers over the Int64 and the UInt64 range together, exactly.
 *
 * asI64() reads a UInt64 as its two's-complement bit pattern, so a QWord of 2^63 or more turns
 * negative in signed arithmetic and compares. Here a number is its sign and its size: a UInt64 is
 * never negative, and every other integer keeps the sign asI64() gives it. The VM uses this when an
 * operand is a UInt64, the compiler for the constants, so that both have the same result. */
#ifndef PSCAL_WIDE_INT_H
#define PSCAL_WIDE_INT_H

#include "core/utils.h"

typedef struct {
    bool neg;
    unsigned long long mag;
} WideInt;

static inline WideInt wideIntOf(Value v) {
    if (VALUE_TYPE(v) == TYPE_UINT64) return (WideInt){ false, VAL_UINT(v) };
    long long s = asI64(v);
    return (WideInt){ s < 0, s < 0 ? 0ULL - (unsigned long long)s : (unsigned long long)s };
}

static inline int wideIntCompare(WideInt x, WideInt y) {
    if (x.neg != y.neg) return x.neg ? -1 : 1;
    int c = (x.mag > y.mag) - (x.mag < y.mag);
    return x.neg ? -c : c;
}

/* x + y, x - y and x * y. False when the size takes more than 64 bits; *r then has the low 64. */
static inline bool wideIntAdd(WideInt x, WideInt y, WideInt* r) {
    r->neg = x.neg;
    if (x.neg == y.neg) return !__builtin_add_overflow(x.mag, y.mag, &r->mag);
    if (x.mag >= y.mag) {
        r->mag = x.mag - y.mag;
    } else {
        r->mag = y.mag - x.mag;
        r->neg = y.neg;
    }
    return true;
}
static inline bool wideIntSubtract(WideInt x, WideInt y, WideInt* r) {
    y.neg = !y.neg && y.mag != 0;
    return wideIntAdd(x, y, r);
}
static inline bool wideIntMultiply(WideInt x, WideInt y, WideInt* r) {
    r->neg = x.neg != y.neg;
    return !__builtin_mul_overflow(x.mag, y.mag, &r->mag);
}

/* y is not 0. Both truncate, as for the signed types: the quotient's sign combines the operands'
 * signs, and the remainder takes the dividend's. */
static inline WideInt wideIntDivide(WideInt x, WideInt y) { return (WideInt){ x.neg != y.neg, x.mag / y.mag }; }
static inline WideInt wideIntModulo(WideInt x, WideInt y) { return (WideInt){ x.neg, x.mag % y.mag }; }

/* The 64-bit word a result is stored in. Like every other integer operation the result only has to
 * fit 64 bits read one way or the other, [INT64_MIN, UINT64_MAX], and false says that it doesn't: a
 * negative one wraps (QWord 0 - 1 is High(QWord)) the way a narrower unsigned type wraps at its store. */
static inline bool wideIntToBits(WideInt r, unsigned long long* out) {
    *out = r.neg ? 0ULL - r.mag : r.mag;
    return !r.neg || r.mag <= (1ULL << 63);
}

#endif
