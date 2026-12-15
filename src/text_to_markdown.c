#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "cmark.h"
#include "cmark_ctype.h"
#include "houdini.h"
#include "inlines.h"
#include "utf8.h"

// One action per input byte. Expand backwards in the same allocation once
// delimiter and link recognition have determined the final size.
// cmark_protect_links writes 1 at each separator requiring a backslash.
enum { COPY, ESCAPE = 1, SPACE, TAB, LF, HARD_BREAK, BOM, SKIP, VT, FF, PIPE };
static const char *const replacements[] = {"",      "\\",    "&#32;",    "&#9;",
                                           "&#10;", "\\\n",  "&#65279;", "",
                                           "&#11;", "&#12;", "&#124;"};

static bool newline(unsigned char c) { return c == '\n' || c == '\r'; }

static bool entity(const unsigned char *s, bufsize_t n) {
  // An HTML entity decodes to at most two UTF-8 code points. The decoder
  // never grows this stack buffer, even for a non-BMP numeric reference.
  unsigned char decoded[9];
  cmark_strbuf buf = {NULL, decoded, sizeof(decoded), 0};
  return houdini_unescape_ent(&buf, s, n) > 0;
}

static void protect_block(const unsigned char *s, bufsize_t n,
                          unsigned char *mark, int options, bool continuation) {
  unsigned char c = s[0];
  bufsize_t i = 0;
  if (cmark_isdigit(c)) {
    while (i < n && i < 9 && cmark_isdigit(s[i]))
      ++i;
    if (i < n && (s[i] == '.' || s[i] == ')') &&
        (i + 1 == n || cmark_isspace(s[i + 1])))
      mark[i] = ESCAPE;
    return;
  }
  if (c == '#') {
    while (i < n && s[i] == '#')
      ++i;
    if (i <= 6 && (i == n || cmark_isspace(s[i])))
      mark[0] = ESCAPE;
  } else if (c == '>' ||
             (strchr("-+*", c) && (n == 1 || cmark_isspace(s[1]))) ||
             (n >= 3 && (c == '~' || c == '`') && s[1] == c && s[2] == c)) {
    mark[0] = ESCAPE;
  } else if (c == '-' || c == '_' || c == '*' || c == '=') {
    int count = 0;
    for (; i < n; ++i) {
      if (s[i] == c)
        ++count;
      else if (!cmark_isspace(s[i]))
        break;
    }
    if (i == n &&
        ((count >= 3 && c != '=') || (continuation && (c == '-' || c == '='))))
      mark[0] = ESCAPE;
  }
  if (options & CMARK_OPT_NO_EXTENSIONS)
    return;
  if ((c == ':' && (options & CMARK_OPT_ALERTS) && n >= 3 && s[1] == ':' &&
       s[2] == ':') ||
      (c == '$' && n >= 2 &&
       (s[1] == '$' ||
        ((options & CMARK_OPT_TOC) && (s[1] == '{' || s[1] == '<')))) ||
      (c == '\\' && n >= 6 && !memcmp(s, "\\begin", 6)))
    mark[0] = ESCAPE;
  // A delimiter row can turn the preceding paragraph line into a table.
  if (continuation && strchr("|:-", c)) {
    for (i = 0; i < n && strchr("|:- \t", s[i]); ++i)
      ;
    if (i == n && memchr(s, '-', n))
      mark[0] = ESCAPE;
  }
}

static int32_t neighbor(const unsigned char *s, bufsize_t n, bufsize_t i,
                        const unsigned char *mark) {
  if (i < 0 || i >= n)
    return '\n';
  // Numeric references and hard breaks put punctuation next to the run.
  if (mark[i] > ESCAPE)
    return '&';
  while (i > 0 && (s[i] & 0xc0) == 0x80)
    --i;
  int32_t cp;
  cmark_utf8proc_iterate(s + i, n - i, &cp);
  return cp;
}

// Scan runs from the right. Protect openers, not every occurrence of the
// marker. A protected run cannot subsequently close another opener. Whole
// runs are protected together so no smaller, newly active run is exposed.
static void protect_delimiters(const unsigned char *s, bufsize_t n,
                               unsigned char *mark, int options, bool fragment,
                               bool label) {
  bool closer[128] = {false};
  bool extensions = !(options & CMARK_OPT_NO_EXTENSIONS);
  for (bufsize_t end = n, start; end > 0; end = start) {
    start = end - 1;
    unsigned char c = s[start];
    if (c >= 128 || !strchr(extensions ? "*_`=~^$" : "*_`~", c))
      continue;
    while (start > 0 && s[start - 1] == c)
      --start;
    bool open = true, close = true;
    bool script =
        extensions && ((c == '~' && (options & CMARK_OPT_SUBSCRIPT)) ||
                       (c == '^' && (options & CMARK_OPT_SUPERSCRIPT)));
    if (c == '*' || c == '_' ||
        (extensions && (c == '=' || c == '~') && !script)) {
      if ((c == '=' || c == '~') && end - start < 2)
        continue;
      cmark_delimiter_flanking(c, neighbor(s, n, start - 1, mark),
                               neighbor(s, n, end, mark), &open, &close);
    } else if (!script && c != '`' && c != '$') {
      continue;
    }
    // Code, math and script scanners can look past the closing bracket of
    // a label. Backtick runs also ignore backslash escapes inside a span.
    bool cross_label = label && (c == '`' || c == '$' || script);
    // A structural separator such as <br> can turn a non-flanking edge
    // into an opener or closer even when the whole field is one marker.
    bool cross_fragment = fragment && (start == 0 || end == n || open || close);
    if (mark[start] || cross_label || cross_fragment ||
        (c == '$' && end - start > 2) || (open && closer[c])) {
      memset(mark + start, ESCAPE, end - start);
      if (c == '`')
        closer[c] = true;
    } else if (close) {
      closer[c] = true;
    }
  }
}

static bool analyze(const unsigned char *s, bufsize_t n, unsigned char *mark,
                    cmark_text_context context, int options) {
  bool fragment = context == CMARK_TEXT_INLINE;
  bool label =
      context == CMARK_TEXT_LINK_LABEL || context == CMARK_TEXT_IMAGE_ALT;
  bool block = fragment || context == CMARK_TEXT_PARAGRAPH ||
               context == CMARK_TEXT_SETEXT_HEADING ||
               context == CMARK_TEXT_LIST_ITEM;
  bool delims = false, links = false;
  bufsize_t line = 0;
  for (bufsize_t i = 0; i < n; ++i) {
    unsigned char c = s[i], next = i + 1 < n ? s[i + 1] : 0;
    if (!c)
      return false;
    if (newline(c)) {
      if (context != CMARK_TEXT_PARAGRAPH)
        return false;
      if (i > line)
        protect_block(s + line, i - line, mark + line, options, line > 0);
      bool empty = i == line;
      if (c == '\r' && next == '\n')
        mark[i++] = SKIP;
      line = i + 1;
      mark[i] = empty || line == n || newline(s[line]) ? LF : HARD_BREAK;
      continue;
    }
    if (c >= 128) {
      int32_t cp;
      int bytes = cmark_utf8proc_iterate(s + i, n - i, &cp);
      if (bytes <= 0)
        return false;
      if (i == 0 && cp == 0xfeff) {
        mark[0] = mark[1] = SKIP;
        mark[2] = BOM;
      }
      i += bytes - 1;
      continue;
    }
    if (c == ' ' && (i == line || !next || newline(next)))
      mark[i] = SPACE;
    else if (c == '\t' || c == '\v' || c == '\f')
      mark[i] = c == '\t' ? TAB : c == '\v' ? VT : FF;
    // With a dash underline, even an escaped pipe can admit a one-column
    // viewer table: header detection tests for the raw byte before unescaping.
    else if (c == '|' && context == CMARK_TEXT_SETEXT_HEADING &&
             (options & CMARK_OPT_VIEWER_COMPAT) &&
             !(options & CMARK_OPT_NO_EXTENSIONS))
      mark[i] = PIPE;
    else if (c == '[' || (c == ']' && (fragment || label)) ||
             (c == '^' && i == 0 && (label || fragment)) ||
             (c == '|' && context == CMARK_TEXT_TABLE_CELL) ||
             (c == '\\' &&
              (!next || cmark_ispunct(next) || cmark_isspace(next))) ||
             (c == '<' && next && !cmark_isspace(next) && next != '>') ||
             (c == '&' && entity(s + i + 1, n - i - 1)) ||
             ((options & CMARK_OPT_SMART) &&
              (c == '\'' || c == '"' || (c == '-' && next == '-') ||
               (c == '.' && next == '.' && i + 2 < n && s[i + 2] == '.'))))
      mark[i] = ESCAPE;
    if (strchr("*_`=~^$", c))
      delims = true;
    if (c == '.' || c == '@' || c == ':' || (c == '/' && next == '/'))
      links = true;
  }
  if (block && line < n)
    protect_block(s + line, n - line, mark + line, options, line > 0);
  // A list marker can complete a thematic break ("- --" or "* **").
  if (context == CMARK_TEXT_LIST_ITEM && n == 2 && s[0] == s[1] &&
      (s[0] == '-' || s[0] == '*'))
    mark[0] = ESCAPE;
  if (context == CMARK_TEXT_ATX_HEADING || fragment) {
    bufsize_t i = n;
    while (i && s[i - 1] == '#')
      --i;
    if (i < n && (!i || cmark_isspace(s[i - 1])))
      mark[i] = ESCAPE;
  }
  if (delims)
    protect_delimiters(s, n, mark, options, fragment, label);
  if (links && !label && (options & CMARK_OPT_LINKIFY) &&
      !(options & CMARK_OPT_NO_EXTENSIONS)) {
    // Each literal escape splits linkify's text run. Analyze those runs
    // separately, so a newly exposed hostname also gets protected.
    for (bufsize_t i = 0; i < n;) {
      bufsize_t first = i;
      while (i < n && !mark[i])
        ++i;
      if (i > first)
        cmark_protect_links(s + first, i - first, mark + first);
      ++i;
    }
  }
  return true;
}

char *cmark_text_to_markdown(const char *text, size_t len,
                             cmark_text_context context, int parse_options) {
  if (!text || len > INT32_MAX / 2 || (unsigned)context > CMARK_TEXT_TABLE_CELL)
    return NULL;
  // Unlike the parser's abort-on-OOM buffers this API is also used by
  // fallible C callers. The default allocator's free is the C runtime free.
  unsigned char *out = calloc(len + 1, 1);
  if (!out || !analyze((const unsigned char *)text, (bufsize_t)len, out,
                       context, parse_options)) {
    free(out);
    return NULL;
  }
  size_t size = len;
  for (size_t i = 0; i < len; ++i) {
    if (out[i] != COPY) {
      size += strlen(replacements[out[i]]);
      if (out[i] != ESCAPE)
        --size;
      if (size > INT32_MAX / 2) {
        free(out);
        return NULL;
      }
    }
  }
  if (size > len) {
    unsigned char *grown = realloc(out, size + 1);
    if (!grown) {
      free(out);
      return NULL;
    }
    out = grown;
  }
  out[size] = 0;
  for (size_t i = len; i;) {
    unsigned char action = out[--i];
    if (action <= ESCAPE)
      out[--size] = (unsigned char)text[i];
    if (action != COPY) {
      if (action == BOM)
        i -= 2;
      else if ((action == LF || action == HARD_BREAK) && i && text[i] == '\n' &&
               text[i - 1] == '\r')
        --i;
      size_t bytes = strlen(replacements[action]);
      size -= bytes;
      memcpy(out + size, replacements[action], bytes);
    }
  }
  return (char *)out;
}
