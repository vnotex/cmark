#include <cmark.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "test_utils.h"

#define VIEWER (CMARK_OPT_VIEWER | CMARK_OPT_LINKIFY)
#define COUNT(a) (sizeof(a) / sizeof((a)[0]))

typedef struct {
  cmark_text_context context;
  const char *before;
  const char *after;
  int task;
} field;

static const field fields[] = {
    {CMARK_TEXT_PARAGRAPH, "", "", -1},
    {CMARK_TEXT_INLINE, "before ", " after", -1},
    {CMARK_TEXT_ATX_HEADING, "## ", "", -1},
    {CMARK_TEXT_SETEXT_HEADING, "", "\n===", -1},
    {CMARK_TEXT_SETEXT_HEADING, "", "\n---", -1},
    {CMARK_TEXT_LIST_ITEM, "- ", "", -1},
    {CMARK_TEXT_TASK_ITEM, "- [ ] ", "", 0},
    {CMARK_TEXT_TASK_ITEM, "- [X] ", "", 1},
    {CMARK_TEXT_LINK_LABEL, "[", "](/target)", -1},
    {CMARK_TEXT_IMAGE_ALT, "![", "](/target)", -1},
    {CMARK_TEXT_TABLE_CELL, "|a|b|\n|---|---|\n|", "|end|", -1}};

static cmark_node *only_child(cmark_node *parent, cmark_node_type type) {
  cmark_node *n = cmark_node_first_child(parent);
  return n && !cmark_node_next(n) && cmark_node_get_type(n) == type ? n : NULL;
}

// Text may be split at escapes or entities. Reject all non-text nodes except
// hard breaks between nonempty lines, and require those breaks at each join.
static int literal(cmark_node *parent, const char *expected) {
  const char *p = expected;
  for (cmark_node *n = cmark_node_first_child(parent); n;
       n = cmark_node_next(n)) {
    if (cmark_node_get_type(n) == CMARK_NODE_LINEBREAK) {
      if (*p != '\n' || p == expected || p[-1] == '\n' || !p[1] || p[1] == '\n')
        return 0;
      ++p;
    } else if (cmark_node_get_type(n) == CMARK_NODE_TEXT) {
      const char *s = cmark_node_get_literal(n);
      for (; *s; ++s, ++p) {
        if (*s != *p || (*p == '\n' && p != expected && p[-1] != '\n' && p[1] &&
                         p[1] != '\n'))
          return 0;
      }
    } else {
      return 0;
    }
  }
  return !*p;
}

static int matches(cmark_node *doc, const field *f, const char *expected) {
  cmark_node *block = cmark_node_first_child(doc);
  if (!block || cmark_node_next(block))
    return 0;
  switch (f->context) {
  case CMARK_TEXT_PARAGRAPH:
  case CMARK_TEXT_INLINE:
    return cmark_node_get_type(block) == CMARK_NODE_PARAGRAPH &&
           literal(block, expected);
  case CMARK_TEXT_ATX_HEADING:
  case CMARK_TEXT_SETEXT_HEADING:
    return cmark_node_get_type(block) == CMARK_NODE_HEADING &&
           cmark_node_get_heading_level(block) ==
               (f->context == CMARK_TEXT_SETEXT_HEADING && f->after[1] == '='
                    ? 1
                    : 2) &&
           literal(block, expected);
  case CMARK_TEXT_TASK_ITEM:
  case CMARK_TEXT_LIST_ITEM: {
    cmark_node *item = only_child(block, CMARK_NODE_ITEM);
    cmark_node *para = item ? only_child(item, CMARK_NODE_PARAGRAPH) : NULL;
    return cmark_node_get_type(block) == CMARK_NODE_LIST && para &&
           cmark_node_get_task_checked(item) == f->task &&
           literal(para, expected);
  }
  case CMARK_TEXT_LINK_LABEL:
  case CMARK_TEXT_IMAGE_ALT: {
    cmark_node *link = only_child(block, f->context == CMARK_TEXT_LINK_LABEL
                                             ? CMARK_NODE_LINK
                                             : CMARK_NODE_IMAGE);
    return cmark_node_get_type(block) == CMARK_NODE_PARAGRAPH && link &&
           strcmp(cmark_node_get_url(link), "/target") == 0 &&
           literal(link, expected);
  }
  case CMARK_TEXT_TABLE_CELL: {
    cmark_node *row = cmark_node_first_child(block);
    for (int i = 0; i < 3; ++i) {
      if (!row || cmark_node_get_type(row) != CMARK_NODE_TABLE_ROW)
        return 0;
      if (i != 2)
        row = cmark_node_next(row);
    }
    cmark_node *cell = cmark_node_first_child(row);
    cmark_node *end = cell ? cmark_node_next(cell) : NULL;
    return cmark_node_get_type(block) == CMARK_NODE_TABLE &&
           !cmark_node_next(row) && end && !cmark_node_next(end) &&
           cmark_node_get_type(cell) == CMARK_NODE_TABLE_CELL &&
           cmark_node_get_type(end) == CMARK_NODE_TABLE_CELL &&
           literal(cell, expected) && literal(end, "end");
  }
  }
  return 0;
}

static char *wrap(const field *f, const char *text, const char *tail) {
  size_t len =
      strlen(f->before) + strlen(text) + strlen(f->after) + strlen(tail);
  char *s = malloc(len + 1);
  if (!s)
    abort();
  snprintf(s, len + 1, "%s%s%s%s", f->before, text, f->after, tail);
  return s;
}

static int round_trip(const field *f, const char *input, const char *expected,
                      int options) {
  char *md = cmark_text_to_markdown(input, strlen(input), f->context, options);
  if (!md) {
    fprintf(stderr, "encoder rejected context %d options %x input <%.200s>\n",
            f->context, options, input);
    return 0;
  }
  // Even shortcut references must stay literal when defined elsewhere.
  char *source = wrap(f, md, "\n\n[ref]: /elsewhere\n");
  char *inline_text =
      f->context == CMARK_TEXT_INLINE ? wrap(f, expected, "") : NULL;
  cmark_node *doc = cmark_parse_document(source, strlen(source), options);
  int ok = doc && matches(doc, f, inline_text ? inline_text : expected);
  if (!ok) {
    char *xml = doc ? cmark_render_xml(doc, 0) : NULL;
    fprintf(stderr,
            "context %d task %d options %x input <%.200s>\n"
            "expected <%.200s>\nsource <%.400s>\n%.2000s\n",
            f->context, f->task, options, input,
            inline_text ? inline_text : expected, source,
            xml ? xml : "parse failed");
    cmark_get_default_mem_allocator()->free(xml);
  }
  cmark_node_free(doc);
  free(inline_text);
  free(source);
  cmark_get_default_mem_allocator()->free(md);
  return ok;
}

static int readability(void) {
  static const struct {
    const char *input;
    const char *expected;
    cmark_text_context context;
  } cases[] = {{"Branch & Topic", "Branch & Topic", CMARK_TEXT_PARAGRAPH},
               {"#old-plan", "#old-plan", CMARK_TEXT_PARAGRAPH},
               {"foo_bar_baz", "foo_bar_baz", CMARK_TEXT_PARAGRAPH},
               {"C++ (Qt 6.9)", "C++ (Qt 6.9)", CMARK_TEXT_PARAGRAPH},
               {"a < b > c", "a < b > c", CMARK_TEXT_PARAGRAPH},
               {"2 * 3 = 6", "2 * 3 = 6", CMARK_TEXT_PARAGRAPH},
               {"Version 1.2.3", "Version 1.2.3", CMARK_TEXT_PARAGRAPH},
               {"Hello, world!", "Hello, world!", CMARK_TEXT_PARAGRAPH},
               {"*plain*", "\\*plain*", CMARK_TEXT_PARAGRAPH},
               {"<Plan>", "\\<Plan>", CMARK_TEXT_PARAGRAPH},
               {"[link](url)", "\\[link](url)", CMARK_TEXT_PARAGRAPH},
               {"Release #", "Release \\#", CMARK_TEXT_ATX_HEADING},
               {"Release #", "Release #", CMARK_TEXT_PARAGRAPH}};
  for (size_t i = 0; i < COUNT(cases); ++i) {
    char *md = cmark_text_to_markdown(cases[i].input, strlen(cases[i].input),
                                      cases[i].context, VIEWER);
    int ok = md && strcmp(md, cases[i].expected) == 0;
    if (!ok)
      fprintf(stderr, "input <%s> expected <%s> got <%s>\n", cases[i].input,
              cases[i].expected, md ? md : "NULL");
    cmark_get_default_mem_allocator()->free(md);
    if (!ok)
      return 0;
  }
  return 1;
}

static int all_fields(void) {
  static const char *const inputs[] = {
      " ",
      "   ",
      "\t",
      "  leading",
      "trailing  ",
      "\tindented\t",
      "a\tb",
      "#",
      "## title",
      "Release #",
      "Release ###  ",
      "title\t##",
      "a \\#",
      "-",
      "--",
      "**",
      "price $$$ today",
      "https://example.org/a https://example.org/b",
      "https://a.com/\xE4\xB8\xAD,b.com",
      "- item",
      "1. item",
      "2) item",
      "+ item",
      "* item",
      "> quote",
      "---",
      "***",
      "_ _ _",
      "===",
      "```lang",
      "~~~",
      "    code",
      "[ ] todo",
      "[x] done",
      "[X] done",
      "[x]",
      "[ ]\titem",
      "[x]not-task",
      "*plain*",
      "**strong**",
      "***nested***",
      "a_b_c",
      "_a_ __b__",
      "a**b**c",
      "`code`",
      "`` a ` b ``",
      "~~strike~~ ==mark==",
      "H~2~O x^2^",
      "$E=mc^2$",
      "$$x+y$$",
      "$$",
      "\\(x\\)",
      "\\[x\\]",
      "$a\\$b$",
      "[",
      "]",
      "[a[b]c]",
      "](other)",
      "[link](url)",
      "![img](src =50%x20)",
      "[ref]",
      "[ref][]",
      "[text][ref]",
      "![ref]",
      "[ref]: /url",
      "[^a]: note",
      "[[page|alias]]",
      "![[page]]",
      "^[note]",
      "[^a]",
      "[toc]",
      "${TOC}",
      "[[_toc_]]",
      "$<toc{\"level\":[2,3]}>",
      "::: alert-info",
      "<Plan>",
      "</div>",
      "<b>text</b>",
      "<script>alert(1)</script>",
      "<!-- comment -->",
      "<!DOCTYPE html>",
      "<?xml?>",
      "<![CDATA[x]]>",
      "&amp; &#42; &#x41; &copy;",
      "&notanentity;",
      "a < b > c",
      "<https://example.org>",
      "<me@example.org>",
      "https://example.org/a_(b)",
      "www.example.org, person+tag@example.com; example.com",
      "x|y",
      "|---|---|",
      "\\|",
      "\\\\|",
      "`x|y`",
      "\\",
      "\\\\",
      "C:\\tmp\\file",
      "\\*a\\*",
      "a\\]b",
      "\xE4\xB8\xAD\xE6\x96\x87 *\xC3\xA9* e\xCC\x81 \xF0\x9F\x98\x80",
      "\xC2\xA0_foo_\xE3\x80\x82",
      "\xEF\xBB\xBFtitle",
      "\"a\" 'b' -- --- ..."};
  for (size_t i = 0; i < COUNT(fields); ++i)
    for (size_t j = 0; j < COUNT(inputs); ++j)
      if (!round_trip(&fields[i], inputs[j], inputs[j], VIEWER))
        return 0;
  return 1;
}

static int parse_options(void) {
  static const int options[] = {
      CMARK_OPT_DEFAULT,
      CMARK_OPT_NO_EXTENSIONS,
      CMARK_OPT_SMART,
      CMARK_OPT_LINKIFY,
      CMARK_OPT_VIEWER,
      VIEWER | CMARK_OPT_HTML_AS_TEXT,
      VIEWER | CMARK_OPT_SMART | CMARK_OPT_SOURCE_SYNTAX,
      VIEWER | CMARK_OPT_NO_EXTENSIONS | CMARK_OPT_SMART};
  static const char *const inputs[] = {
      "\"quoted\" 'a' don't -- --- ...",
      "<b>text</b> <https://example.org>",
      "H~2~O x^2^ ==mark== ~~strike~~ $x$ [[wiki]] ^[footnote]",
      "example.org https://example.org/x www.example.org user@example.org",
      "https://\xE4\xBE\x8B\xE5\xAD\x90.\xE6\xB5\x8B\xE8\xAF\x95/path",
      "[ref] ![ref] [text][ref]",
      "::: alert-warning",
      "[toc]"};
  for (size_t i = 0; i < COUNT(options); ++i)
    for (size_t j = 0; j < COUNT(inputs); ++j)
      if (!round_trip(&fields[0], inputs[j], inputs[j], options[i]))
        return 0;
  return 1;
}

static int multiline(void) {
  static const struct {
    const char *input;
    const char *expected;
  } cases[] = {
      {"a\rb\r\nc\nd", "a\nb\nc\nd"},
      {"\r\n", "\n"},
      {"\n\n", "\n\n"},
      {"\na\r\n\rb\n", "\na\n\nb\n"},
      {"a  \n  b\n\t\nc\\\nd", "a  \n  b\n\t\nc\\\nd"},
      {"a\n# heading\n> q\n- item\n---", "a\n# heading\n> q\n- item\n---"},
      {"---\nkey: value\n---", "---\nkey: value\n---"},
      {"|a|b|\n|---|---|\n|c|d|", "|a|b|\n|---|---|\n|c|d|"},
      {"$$\nx+y\n$$", "$$\nx+y\n$$"},
      {"*one\ntwo*", "*one\ntwo*"},
      {"`one\ntwo`", "`one\ntwo`"},
      {"[a\nb](url)", "[a\nb](url)"}};
  for (size_t i = 0; i < COUNT(cases); ++i)
    if (!round_trip(&fields[0], cases[i].input, cases[i].expected, VIEWER))
      return 0;
  return 1;
}

static int inline_boundaries(void) {
  static const char *const markers[] = {"*", "_", "~~", "==", "`", "$"};
  for (size_t i = 0; i < COUNT(markers); ++i) {
    const char *marker = markers[i];
    char *md = cmark_text_to_markdown(marker, strlen(marker), CMARK_TEXT_INLINE,
                                      VIEWER);
    if (!md)
      return 0;
    char source[32], html[32];
    snprintf(source, sizeof(source), "a %s<br>%s b", md, md);
    snprintf(html, sizeof(html), "<p>a %s<br>%s b</p>\n", marker, marker);
    cmark_get_default_mem_allocator()->free(md);
    if (!test_html(source, html, VIEWER | CMARK_OPT_UNSAFE))
      return 0;
  }
  return 1;
}

static int combinations(void) {
  static const char punctuation[] = "!\"#$%&'()*+,-./:;<=>?@[\\]^_`{|}~";
  char text[] = "?a?";
  for (size_t i = 0; i < sizeof(punctuation) - 1; ++i) {
    text[0] = punctuation[i];
    for (size_t j = 0; j < sizeof(punctuation) - 1; ++j) {
      text[2] = punctuation[j];
      if (!round_trip(&fields[(i + j) % COUNT(fields)], text, text,
                      VIEWER | CMARK_OPT_SMART))
        return 0;
    }
  }
  return 1;
}

static int long_runs(void) {
  static const char runs[] = "*[`$~\\";
  char text[4097];
  for (size_t i = 0; i < sizeof(runs) - 1; ++i) {
    memset(text, runs[i], sizeof(text) - 1);
    text[sizeof(text) / 2] = 'x';
    text[sizeof(text) - 1] = '\0';
    if (!round_trip(&fields[0], text, text, VIEWER))
      return 0;
  }
  return 1;
}

int main(void) {
  CASE(readability);
  CASE(all_fields);
  CASE(parse_options);
  CASE(multiline);
  CASE(inline_boundaries);
  CASE(combinations);
  CASE(long_runs);
  return 0;
}
