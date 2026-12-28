// A highlighting grammar for Raku (and NQP, which reads as Raku here).
// Raku can't be told apart token by token without knowing what came before
// (a "/" divides or opens a regex, a "<" compares or quotes words), so every
// token comes from the scanner in src/scanner.c, which keeps that state.
// The tree is flat: one node for each token.

// In the order of the scanner's Token enum. `driver names` (test/) checks it.
const KINDS = [
  "comment",
  "pod",
  "pod_directive",
  "pod_heading",
  "string",
  "escape",
  "regex",
  "regex_quantifier",
  "regex_anchor",
  "character_class",
  "number",
  "version",
  "variable",
  "attribute_variable",
  "placeholder_variable",
  "special_variable",
  "dynamic_variable",
  "compiler_variable",
  "self",
  "scope_declarator",
  "routine_declarator",
  "package_declarator",
  "import",
  "pragma",
  "phaser",
  "trait",
  "control_flow",
  "statement_prefix",
  "word_operator",
  "type",
  "function",
  "call",
  "method",
  "nqp_op",
  "constant",
  "pair_key",
  "trait_name",
  "regex_adverb",
  "label",
  "identifier",
  "operator",
  "meta_operator",
  "ternary_operator",
  "arrow",
  "stub",
  "punctuation",
];

export default grammar({
  name: "raku",
  externals: $ => KINDS.map(kind => $[kind]),
  rules: {
    source_file: $ => repeat($._token),
    _token: $ => choice(...KINDS.map(kind => $[kind])),
  },
});
