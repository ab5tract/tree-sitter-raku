# tree-sitter-raku

A [Raku](https://raku.org) grammar for [tree-sitter](https://tree-sitter.github.io),
made for syntax highlighting. It reads NQP too.

The tree is flat: a `source_file` with one named node for each token, 46 kinds
in all. Raku programs can change their own syntax as they are compiled, so the
scanner works out what each token is from what stands around it, and doesn't
build statements or expressions.

## Use

```toml
[dependencies]
tree-sitter = "0.27"
tree-sitter-raku = "0.1"
```

```rust
let mut parser = tree_sitter::Parser::new();
parser
    .set_language(&tree_sitter_raku::LANGUAGE.into())
    .expect("Error loading Raku parser");
let tree = parser.parse("my $x = 1;", None).unwrap();
assert_eq!(tree.root_node().child(0).unwrap().kind(), "scope_declarator");
```

`tree_sitter_raku::HIGHLIGHTS_QUERY` is the highlight query, with the usual
capture names.

## Kinds

| Kinds | Examples, in the same order |
| :--- | :--- |
| `comment`, `pod`, `pod_directive`, `pod_heading` | `# note`, Pod text, `=begin pod`, the text after `=head1` |
| `string`, `escape` | `'text'`, `<a b>`, `\n` |
| `regex`, `regex_quantifier`, `regex_anchor`, `regex_adverb`, `character_class` | `/abc/`, `+` `**` `%`, `^` `$` `<<`, `:i`, `<[a..z]>` |
| `number`, `version` | `42`, `v6.d` |
| `variable`, `attribute_variable`, `placeholder_variable` | `$x`, `$.x` `$!x`, `$^a` `$:b` |
| `special_variable`, `dynamic_variable`, `compiler_variable`, `self` | `$_` `$/` `$0`, `$*OUT`, `$?FILE` `::?CLASS`, `self` |
| `scope_declarator`, `routine_declarator`, `package_declarator` | `my` `has` `constant`, `sub` `multi` `token`, `class` `role` `enum` |
| `import`, `pragma` | `use` `need`, the `strict` of `use strict` |
| `phaser`, `statement_prefix`, `control_flow` | `BEGIN` `LEAVE`, `do` `try` `gather`, `if` `for` `return` |
| `trait`, `trait_name` | `is` `does` `of`, the `rw` of `is rw` |
| `type`, `function`, `constant`, `label`, `identifier` | `Int:D`, the `f` of `sub f`, the `answer` of `constant answer`, the `LOOP` of `LOOP:`, any other name |
| `call`, `method`, `nqp_op` | `say 1`, the `elems` of `.elems`, `nqp::add_i(1, 2)` |
| `pair_key` | the `x` of `x => 1`, `:rw` |
| `operator`, `word_operator`, `meta_operator`, `ternary_operator` | `+` `(<)`, `eq` `x` `and`, `Z+` `[+]` `»`, `??` `!!` |
| `arrow`, `stub`, `punctuation` | `->` `-->`, `...` standing for a body, `;` `{` `,` |

## Limits

- There are no nodes for statements, blocks or expressions, so the grammar is no
  use for folding, indenting or finding a definition's extent.
- There are never `ERROR` nodes. Broken code gives tokens like any other.
- An operator, a term or a slang that a program declares or imports isn't known
  as one.
- `!!!` is read as `!!` and `!`, both `operator`, and `<->` as `<` and `->`.
- The `...` of `R...`, `X...` and `Z...` is called a `stub`.
- In a regex, the `$` of `$.x` and `$^a` is called a `regex_anchor`, and a
  `%` with nothing before it a `regex_quantifier`.
- `Seq` straight after a call without parentheses, as in `is-deeply Seq.new(1)`,
  is called a `word_operator`: `S` before `eq`.
- The `«` and `»` of `P::«$k»` are called `meta_operator`.
- No editor has been tried with it, and it hasn't been built for wasm.

## Changing it

The grammar is [src/scanner.c](src/scanner.c); [grammar.js](grammar.js) only lists
the kinds. After a change there run `tree-sitter generate` (CLI 0.27.2). The kinds
must stand in the same order in both files. [test/README.md](test/README.md) has
the tests.

## Credit

The word lists and many of the rules come from
[vim-raku](https://github.com/Raku/vim-raku), Raku's syntax file for Vim, under
its MIT licence ([LICENSE.vim-raku](LICENSE.vim-raku)). The rest is MIT too
([LICENSE](LICENSE)).
