# Object Layout

The runtime represents an object as a record structure where fields are
stored sequentially in memory.  Each field occupies one slot in an array
of `FieldValue` entries and can therefore be addressed by a zero‑based
index.

```
+----+----------------+-----------------+-----+
| 0  | 1              | 2               | ... |
+----+----------------+-----------------+-----+
|__vtable| field1     | field2          |     |
+----+----------------+-----------------+-----+
```

* **Slot 0** – reserved for the hidden `__vtable` pointer.
* **Inherited fields** – occupy the lowest indices after `__vtable`.
* **Declared fields** – appended in the order they appear in the class
  declaration.

Code generation uses these offsets directly which enables tooling to
predict the in‑memory layout without performing name based lookups at
runtime.

## Representation

A record value is one `RecordObj` allocation: the header followed by its
`FieldValue` entries (`field_block`), each `next`‑linked to the one after it.
Copying a record (copy‑on‑write clone, by‑value argument, return) is one
allocation plus a copy of each field's value. Field names are interned
(`pscalInternName`) and shared by every record carrying them. Fields that
overlay one storage cell (a redeclared slot, variant arms of types with no
fixed bytes such as pointers) point at the first such field's value, within
the same block, and a copy keeps that sharing inside the copy.

A Pascal record with variant fields of fixed-size types (integers, reals,
chars, booleans, enumerations, sets, static arrays, short strings, records
of those) keeps Free Pascal's bytes of the record after `field_block`, in
the same allocation (`RecordOverlay`, `RecordObj.has_overlay`): every
field's offset and size as `SizeOf` lays them out, then the bytes. Each such
field keeps its own value; `FieldValue.overlay_index` names it. The overlay
remembers which variant field was used last (`active`): its value is newer
than the bytes. `fieldValueStorage` on another variant field first writes the
active one's value into the bytes, then reads its own value from them, so
`v.i := 70000; v.w` reads the low 16 bits of `i`. A copy or an in-place
assignment carries the bytes and the active field with the values. The
offsets are measured once per type and cached on its `RecordTypeLayout`.

What building a record from its type (`pscalRecordObjCreateForType`)
derives — each field's name, declared type and slot, the vtable slot,
inherited fields — is cached on the type's AST node (`RecordTypeLayout`) and
reused until a symbol or type table changes or a compile starts or ends, so
`new`, `SetLength` of a record array and field metadata lookups on
`ALLOC_OBJECT` objects no longer rescan the procedure table each time.
