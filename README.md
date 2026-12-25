# pscal-core

The shared **PSCAL** runtime and toolkit: the bytecode VM, the AST -> bytecode
compiler, the shared AST, lexer, symbol table, type registry, the builtin
backend, the extended-builtin library, and the `vproc` platform layer.

PSCAL language front ends — Pascal, CLike, Rea, Aether, and the exsh shell —
parse their own syntax into this shared AST and run it on this one VM. They each
build against `pscal-core` rather than carrying their own VM or codegen. This
repository is the foundation they share.

## Build

```sh
cmake -S . -B build
cmake --build build -j
```

Produces `libpscal_core_static.a`. By default the build is minimal and links
only `libm` and threads. Optional features are off unless asked for:
`-DPSCAL_SDL=ON` (graphics and audio), `-DPSCAL_CURL=ON` (HTTP),
`-DPSCAL_SQLITE=ON` and `-DPSCAL_OPENAI=ON` (needs `PSCAL_CURL`).

## Speed

The VM fuses common runs of instructions into 43 load-time superinstructions,
takes fast paths for loops and element access, and keeps small records and
pointer targets on per-thread free lists. `-O0` in any front end turns this
off. `src/vm/vm_native.h` translates a program to C for the front ends'
`--native` and `--build`. A summary is in
[`docs/pscal_vm_overview.md`](docs/pscal_vm_overview.md); the details are in
the umbrella's
[VM manual](https://github.com/emkey1/pscal/blob/main/Docs/pscal_vm_manual/pscal_vm_manual.md)
and [C translation notes](https://github.com/emkey1/pscal/blob/main/Docs/c_backend_scope.md).

## Install

```sh
cmake --install build --prefix /usr/local
```

Installs `libpscal_core_static.a` to `<prefix>/lib`, the public headers to
`<prefix>/include/pscal-core` (preserving the `src/` layout), and the VM docs to
`<prefix>/share/doc/pscal-core`. External projects can then link the runtime
directly instead of vendoring it via FetchContent.

## Docs

VM and runtime reference lives in [`docs/`](docs/):

- [`pscal_vm_overview.md`](docs/pscal_vm_overview.md): VM architecture, speed and an opcode summary
- [`pscal_vm_builtins.md`](docs/pscal_vm_builtins.md): catalog of built-in functions
- [`pscalasm.md`](docs/pscalasm.md): the PSCAL assembler
- [`pscaljson2bc.md`](docs/pscaljson2bc.md): JSON-to-bytecode reference
- [`object_layout.md`](docs/object_layout.md): runtime object layout

## Layout

- `src/vm`, `src/compiler` — the bytecode VM and AST -> bytecode compiler (the ISA).
- `src/ast`, `src/symbol`, `src/lexer`, `src/core` — shared AST, symbol/type tables, lexer, runtime core.
- `src/backend_ast`, `src/ext_builtins` — the builtin dispatch backend and the extended builtin library.
- `src/runtime` — terrain/shader data generators and the `vproc` virtual-process platform layer.
- `src/third_party/yyjson`, `third-party/nextvi`, `lib/noise` — vendored support.

## History

This repository was extracted from the PSCAL monorepo (emkey1/pscal) with full
per-file history preserved.

## License

Licensed under the [Apache License, Version 2.0](LICENSE); see [NOTICE](NOTICE)
for copyright and third-party notices.
