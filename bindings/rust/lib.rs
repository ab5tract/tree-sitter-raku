//! Raku support for the [tree-sitter][] parsing library, made for highlighting.
//!
//! The tree is flat: a `source_file` holding one named node for each token.
//!
//! ```
//! let mut parser = tree_sitter::Parser::new();
//! parser
//!     .set_language(&tree_sitter_raku::LANGUAGE.into())
//!     .expect("Error loading Raku parser");
//! let tree = parser.parse("my $x = 1;", None).unwrap();
//! assert_eq!(tree.root_node().child(0).unwrap().kind(), "scope_declarator");
//! ```
//!
//! [tree-sitter]: https://tree-sitter.github.io/

use tree_sitter_language::LanguageFn;

extern "C" {
    fn tree_sitter_raku() -> *const ();
}

/// The tree-sitter [`LanguageFn`] for this grammar.
pub const LANGUAGE: LanguageFn = unsafe { LanguageFn::from_raw(tree_sitter_raku) };

/// The content of the `node-types.json` file for this grammar.
pub const NODE_TYPES: &str = include_str!("../../src/node-types.json");

/// The syntax highlighting query for this language.
pub const HIGHLIGHTS_QUERY: &str = include_str!("../../queries/highlights.scm");

#[cfg(test)]
mod tests;
