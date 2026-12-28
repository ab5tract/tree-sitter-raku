# Tests

- `cargo test` reads a sample through the Rust binding.
- `tree-sitter test` (CLI 0.27.2) runs `corpus/`: each kind of token, and
  what is easily taken for it.
- `driver.c` checks the scanner over many files, for changes to
  `scanner.c`.

Build the driver against the C library in the `tree-sitter` crate:

```sh
mkdir -p build
T=$(ls -d ~/.cargo/registry/src/*/tree-sitter-0.27.2)
cc -std=gnu11 -O2 -I$T/include -I$T/src -Isrc -o build/driver \
  test/driver.c src/parser.c src/scanner.c $T/src/lib.c
```

For `check` and `edit`, build it with `-g -O1 -fsanitize=address,undefined` too.

1. `driver names src/scanner.c`, after any change to the kinds. An order
   that differs from `grammar.js` names tokens wrongly and nothing else
   reports it.
2. `driver dump FILES` before and after a change, and compare. This is what
   finds state that `serialize` leaves out: every parse goes through it.
3. `driver check` over real files, and over broken ones from `mutate.py`.
4. `driver edit SEED ROUNDS FILES`. It fails when parsing again after an edit
   differs from a fresh parse. Lost state is lost in both, so it passes.
5. Time one opener repeated for 200 KB: `q:to[`, or `/` and then `< `, or
   `a<`. Random damage doesn't find these. Each look ahead needs a limit,
   or a file of them takes minutes.
