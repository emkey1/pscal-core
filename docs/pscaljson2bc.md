# pscaljson2bc — Compile AST JSON to Bytecode

## Name

pscaljson2bc — compile AST JSON (from `--dump-ast-json`) into Pscal VM bytecode

## Synopsis

```
pscaljson2bc [--dump-bytecode | --dump-bytecode-only] [--frontend KIND] [-o OUT.bc] [FILE]
pscaljson2bc -h | --help | -v | --version
```

- `FILE`: Path to an AST JSON file. If omitted or set to `-`, reads JSON from stdin.

## Description

`pscaljson2bc` reads the syntax tree that `pascal`, `rea`, `aether` or `clike`
writes with `--dump-ast-json` and compiles it into Pscal VM bytecode, so that
parsing can happen in one process and code generation later or elsewhere.

The tree is checked as it is read. A tree that no front end writes (a part is
missing, a name is unknown, the text ends in the middle) is refused with the
place where it is wrong:

```
pscaljson2bc: tree.json, line 24, column 13: a node of the type ASSIGN needs "right"
```

`--dump-ast-json` writes the tree of a program with errors too. The messages
are on stderr then, and the front end's exit status is 1.

### What the tree does not hold

The tree is that of one source file, with each node's type but not what that
type is made of. Some programs therefore do not compile from it, or stop when
they reach a name that is missing:

- routines, types and variables of a Pascal unit or of an imported module
  (the built-in routines of `Crt` and `SysUtils` are there);
- methods that a class inherits, and in Rea a method called on what another
  call returned;
- Pascal's anonymous functions that use variables of the routine around them,
  and record constructors with named fields;
- two routines with one name, nested in different routines (refused).

## Options

- `--frontend KIND`
  - The language the tree comes from: `pascal` (the default), `rea`, `aether`,
    `clike` or `shell`. The JSON does not say it, and the compiler and the VM
    need it: Aether counts a text's characters from 0, for example.
- `--dump-bytecode`
  - Also write a listing of the bytecode to stderr.
- `--dump-bytecode-only`
  - Write the listing to stderr and no bytecode.
- `-o OUT.bc`, `--output OUT.bc`
  - Write the bytecode file `OUT.bc`. If omitted, the same bytes go to stdout.
- `-h`, `--help`
  - Show a short usage summary and exit.
- `-v`, `--version`
  - Show the version, the number of the bytecode's version and that of the file
    format, and exit.

## Examples

- Compile Pascal source through its tree, and run the result:

```
build/bin/pascal --dump-ast-json hello.pas | build/bin/pscaljson2bc -o hello.bc
build/bin/pscalvm hello.bc
```

- The same for a CLike program:

```
build/bin/clike --dump-ast-json hello.cl | build/bin/pscaljson2bc --frontend clike > hello.bc
```

- Only look at the bytecode of a saved tree:

```
build/bin/pscaljson2bc --dump-bytecode-only tree.json
```

- Disassemble a bytecode file:

```
build/bin/pscald hello.bc
```

## Exit Status

- `0` on success.
- `1` when the input cannot be read, is no tree, or does not compile, and when
  the output cannot be written. No output file is left then.

## See Also

- `pascal(1)`, `rea(1)`, `aether(1)`, `clike(1)` — the front ends (`--dump-ast-json`)
- `pscalvm(1)` — execute bytecode
- `pscald(1)` — disassemble bytecode
