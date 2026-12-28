// Checks for the scanner, over files of real or broken Raku.
//
//   driver dump FILE...              each token: kind, first byte, end byte
//   driver check FILE...             fails on an error node, a byte outside a
//                                    token that is not white space, or an
//                                    empty token
//   driver edit SEED ROUNDS FILE...  random edits, each parsed again from the
//                                    old tree and compared with a fresh parse
//   driver names SCANNER.C           fails unless the scanner's Token enum and
//                                    the grammar's externals are in one order
//
// test/README.md says how to build and run it.

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "tree_sitter/api.h"
// The language's tables, for `names`. (api.h and parser.h share typedefs.)
#include "../src/tree_sitter/parser.h"

const TSLanguage *tree_sitter_raku(void);

typedef struct {
  char *data;
  uint32_t len;
} Text;

typedef struct {
  TSSymbol kind;
  uint32_t from, to;
} Token;

typedef struct {
  Token *data;
  uint32_t len;
  bool error;
} Tokens;

static Text read_file(const char *path) {
  FILE *f = fopen(path, "rb");
  if (!f) {
    perror(path);
    exit(2);
  }
  fseek(f, 0, SEEK_END);
  long len = ftell(f);
  rewind(f);
  Text t = {malloc((size_t)len + 1), (uint32_t)len};
  if (fread(t.data, 1, t.len, f) != t.len) exit(2);
  t.data[t.len] = 0;
  fclose(f);
  return t;
}

static Tokens tokens(TSTree *tree) {
  TSNode root = ts_tree_root_node(tree);
  uint32_t n = ts_node_child_count(root);
  Tokens out = {malloc(sizeof(Token) * (n + 1)), 0, ts_node_has_error(root)};
  TSTreeCursor c = ts_tree_cursor_new(root);
  if (ts_tree_cursor_goto_first_child(&c)) {
    do {
      TSNode node = ts_tree_cursor_current_node(&c);
      out.data[out.len++] = (Token){ts_node_symbol(node), ts_node_start_byte(node), ts_node_end_byte(node)};
    } while (ts_tree_cursor_goto_next_sibling(&c));
  }
  ts_tree_cursor_delete(&c);
  return out;
}

// The length of the white space character here (0: it isn't one).
static uint32_t space_at(const Text *t, uint32_t i) {
  const unsigned char *p = (const unsigned char *)t->data + i;
  if (*p == ' ' || (*p >= '\t' && *p <= '\r')) return 1;
  if (p[0] == 0xC2 && (p[1] == 0x85 || p[1] == 0xA0)) return 2;
  if (i + 2 >= t->len) return 0;
  if (p[0] == 0xE1 && p[1] == 0x9A && p[2] == 0x80) return 3;
  if (p[0] == 0xE2 && p[1] == 0x80 && ((p[2] >= 0x80 && p[2] <= 0x8A) || p[2] == 0xA8 || p[2] == 0xA9 || p[2] == 0xAF)) return 3;
  if (p[0] == 0xE2 && p[1] == 0x81 && p[2] == 0x9F) return 3;
  if (p[0] == 0xE3 && p[1] == 0x80 && p[2] == 0x80) return 3;
  if (p[0] == 0xEF && p[1] == 0xBB && p[2] == 0xBF) return 3;
  return 0;
}

static uint32_t uncovered(const Text *t, uint32_t from, uint32_t to) {
  uint32_t n = 0;
  while (from < to) {
    uint32_t len = space_at(t, from);
    if (!len) n++;
    from += len ? len : 1;
  }
  return n;
}

static bool check(const char *path, const Text *t, const Tokens *k, double ms) {
  uint32_t outside = 0, empty = 0, at = 0;
  for (uint32_t i = 0; i < k->len; i++) {
    outside += uncovered(t, at, k->data[i].from);
    empty += k->data[i].to <= k->data[i].from;
    at = k->data[i].to;
  }
  outside += uncovered(t, at, t->len);
  bool bad = k->error || outside || empty;
  if (bad || ms > 1000) printf("%s %s: error=%d outside=%u empty=%u tokens=%u %.0f ms\n", bad ? "BAD" : "slow", path, k->error, outside, empty, k->len, ms);
  return !bad;
}

static TSPoint point_at(const Text *t, uint32_t byte) {
  TSPoint p = {0, 0};
  for (uint32_t i = 0; i < byte; i++) {
    if (t->data[i] == '\n') p = (TSPoint){p.row + 1, 0};
    else p.column++;
  }
  return p;
}

static uint64_t seed;
static uint32_t below(uint32_t n) {
  seed ^= seed << 13;
  seed ^= seed >> 7;
  seed ^= seed << 17;
  return n ? (uint32_t)((seed >> 11) % n) : 0;
}

// The start of the character this byte is in: half of one is another file.
static uint32_t char_start(const Text *t, uint32_t i) {
  while (i > 0 && i < t->len && ((unsigned char)t->data[i] & 0xC0) == 0x80) i--;
  return i;
}

static bool edits(const char *path, Text t, TSParser *parser, int rounds) {
  static const char *const PIECES[] = {"/", "<", ">", "'", "\"", "{", "}", "(", ")", "[", "]", "#", "\n", " ", ";", "$x", "»", "«", "q:to/E/;\n", "=begin pod\n", "=end pod\n", "token t {", "!!", "...", "??", "is rw", "\\", "a"};
  TSTree *tree = ts_parser_parse_string(parser, NULL, t.data, t.len);
  bool good = true;
  for (int i = 0; i < rounds && good; i++) {
    uint32_t from = char_start(&t, below(t.len + 1)), cut = below(3) ? 0 : below(12);
    if (cut > t.len - from) cut = t.len - from;
    cut = char_start(&t, from + cut) - from;
    const char *piece = below(4) ? PIECES[below(sizeof PIECES / sizeof *PIECES)] : "";
    uint32_t add = (uint32_t)strlen(piece);
    TSInputEdit e = {from, from + cut, from + add, point_at(&t, from), point_at(&t, from + cut), {0, 0}};
    Text next = {malloc(t.len - cut + add + 1), t.len - cut + add};
    memcpy(next.data, t.data, from);
    memcpy(next.data + from, piece, add);
    memcpy(next.data + from + add, t.data + from + cut, t.len - from - cut);
    next.data[next.len] = 0;
    e.new_end_point = point_at(&next, from + add);
    ts_tree_edit(tree, &e);
    TSTree *again = ts_parser_parse_string(parser, tree, next.data, next.len);
    TSTree *fresh = ts_parser_parse_string(parser, NULL, next.data, next.len);
    Tokens a = tokens(again), b = tokens(fresh);
    good = a.len == b.len;
    for (uint32_t k = 0; good && k < a.len; k++) good = a.data[k].kind == b.data[k].kind && a.data[k].from == b.data[k].from && a.data[k].to == b.data[k].to;
    if (!good) printf("BAD %s: edit %d at byte %u differs from a fresh parse\n", path, i, from);
    free(a.data);
    free(b.data);
    ts_tree_delete(tree);
    ts_tree_delete(fresh);
    free(t.data);
    tree = again;
    t = next;
  }
  ts_tree_delete(tree);
  free(t.data);
  return good;
}

static bool names(const char *path) {
  const TSLanguage *lang = tree_sitter_raku();
  Text t = read_file(path);
  char *p = strstr(t.data, "enum Token {");
  if (!p) return false;
  char *end = strchr(p, '}');
  *end = 0;
  uint32_t i = 0;
  bool good = true;
  strtok(p, "\n");
  for (char *line; (line = strtok(NULL, "\n")) != NULL;) {
    char name[64];
    if (sscanf(line, " %63[A-Z0-9_],", name) != 1) continue;
    for (char *c = name; *c; c++)
      if (*c >= 'A' && *c <= 'Z') *c = (char)(*c + 32);
    const char *want = i < lang->external_token_count ? ts_language_symbol_name(lang, lang->external_scanner.symbol_map[i]) : "(none)";
    if (strcmp(name, want) != 0) {
      printf("BAD token %u: the scanner says %s, the grammar %s\n", i, name, want);
      good = false;
    }
    i++;
  }
  if (i != lang->external_token_count) {
    printf("BAD the scanner has %u tokens, the grammar %u\n", i, lang->external_token_count);
    good = false;
  }
  free(t.data);
  if (good) printf("%u names agree\n", i);
  return good;
}

int main(int argc, char **argv) {
  if (argc < 3) return 64;
  const char *mode = argv[1];
  if (strcmp(mode, "names") == 0) return names(argv[2]) ? 0 : 1;
  int first = 2, rounds = 0;
  if (strcmp(mode, "edit") == 0) {
    if (argc < 5) return 64;
    seed = strtoull(argv[2], NULL, 10) * 0x9E3779B97F4A7C15u + 1;
    rounds = atoi(argv[3]);
    first = 4;
  }
  TSParser *parser = ts_parser_new();
  ts_parser_set_language(parser, tree_sitter_raku());
  int bad = 0;
  for (int i = first; i < argc; i++) {
    Text t = read_file(argv[i]);
    if (rounds) {
      bad += !edits(argv[i], t, parser, rounds);
      continue;
    }
    struct timespec a, b;
    clock_gettime(CLOCK_MONOTONIC, &a);
    TSTree *tree = ts_parser_parse_string(parser, NULL, t.data, t.len);
    clock_gettime(CLOCK_MONOTONIC, &b);
    Tokens k = tokens(tree);
    if (strcmp(mode, "dump") == 0) {
      printf("FILE %s\n", argv[i]);
      for (uint32_t n = 0; n < k.len; n++) printf("%s %u %u\n", ts_language_symbol_name(tree_sitter_raku(), k.data[n].kind), k.data[n].from, k.data[n].to);
    } else {
      bad += !check(argv[i], &t, &k, (double)(b.tv_sec - a.tv_sec) * 1e3 + (double)(b.tv_nsec - a.tv_nsec) / 1e6);
    }
    free(k.data);
    ts_tree_delete(tree);
    free(t.data);
  }
  ts_parser_delete(parser);
  return bad ? 1 : 0;
}
