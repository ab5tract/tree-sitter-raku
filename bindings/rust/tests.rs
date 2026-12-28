use tree_sitter::{Parser, Query};

/// The tokens of a source: each one's kind and text.
fn tokens(source: &str) -> Vec<(String, &str)> {
    let mut parser = Parser::new();
    parser.set_language(&super::LANGUAGE.into()).expect("Error loading Raku parser");
    let tree = parser.parse(source, None).unwrap();
    let root = tree.root_node();
    (0..root.child_count())
        .map(|i| root.child(i as _).unwrap())
        .map(|n| (n.kind().to_string(), &source[n.byte_range()]))
        .collect()
}

/// The grammar has no ERROR nodes to look for, so a scanner built or bound
/// wrongly shows only in what it calls each token.
#[test]
fn a_sample_reads_as_it_should() {
    let source = r#"use v6.d;
# say hello
class Greeter {
    has $.name is rw = 'you';
    method greet(--> Str) { "Hi $!name\n" }
}
my @n = 10 / 2, «a é»;
say @n».Str ~~ /^ \d+ $/ ?? 1 !! 0;
"#;
    let want = [
        ("import", "use"),
        ("version", "v6.d"),
        ("punctuation", ";"),
        ("comment", "# say hello"),
        ("package_declarator", "class"),
        ("type", "Greeter"),
        ("punctuation", "{"),
        ("scope_declarator", "has"),
        ("attribute_variable", "$.name"),
        ("trait", "is"),
        ("trait_name", "rw"),
        ("operator", "="),
        ("string", "'you'"),
        ("punctuation", ";"),
        ("routine_declarator", "method"),
        ("function", "greet"),
        ("punctuation", "("),
        ("arrow", "-->"),
        ("type", "Str"),
        ("punctuation", ")"),
        ("punctuation", "{"),
        ("string", "\"Hi "),
        ("attribute_variable", "$!name"),
        ("escape", "\\n"),
        ("string", "\""),
        ("punctuation", "}"),
        ("punctuation", "}"),
        ("scope_declarator", "my"),
        ("variable", "@n"),
        ("operator", "="),
        ("number", "10"),
        ("operator", "/"),
        ("number", "2"),
        ("punctuation", ","),
        ("string", "«a é»"),
        ("punctuation", ";"),
        ("call", "say"),
        ("variable", "@n"),
        ("meta_operator", "»"),
        ("operator", "."),
        ("method", "Str"),
        ("operator", "~~"),
        ("regex", "/"),
        ("regex_anchor", "^"),
        ("escape", "\\d"),
        ("regex_quantifier", "+"),
        ("regex_anchor", "$"),
        ("regex", "/"),
        ("ternary_operator", "??"),
        ("number", "1"),
        ("ternary_operator", "!!"),
        ("number", "0"),
        ("punctuation", ";"),
    ];
    let got = tokens(source);
    let got: Vec<(&str, &str)> = got.iter().map(|(k, t)| (k.as_str(), *t)).collect();
    assert_eq!(got, want);
}

#[test]
fn the_highlight_query_compiles() {
    Query::new(&super::LANGUAGE.into(), super::HIGHLIGHTS_QUERY).unwrap();
}
