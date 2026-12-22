/**
 * Module Content Analyzer - Implementation
 *
 * Performs simple lexical analysis to detect module format patterns.
 * This is NOT a full parser - just enough to detect common patterns.
 */

#include "content_analyzer.h"
#include <ctype.h>
#include <stdbool.h>
#include <string.h>
#include "../util/module_debug.h"

/**
 * Lexer state for content analysis
 */
typedef struct {
  const char* content;
  size_t length;
  size_t pos;
  bool has_esm_pattern;
  bool has_cjs_pattern;
  bool has_umd_pattern;  // UMD pattern: typeof exports, typeof define
} LexerState;

/**
 * Check if character is whitespace
 */
static inline bool is_whitespace(char c) {
  return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

/**
 * Check if character is valid identifier start
 */
static inline bool is_identifier_start(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c == '$';
}

/**
 * Check if character is valid identifier part
 */
static inline bool is_identifier_part(char c) {
  return is_identifier_start(c) || (c >= '0' && c <= '9');
}

/**
 * Peek at current character without advancing
 */
static inline char peek(LexerState* state) {
  if (state->pos >= state->length) {
    return '\0';
  }
  return state->content[state->pos];
}

/**
 * Peek at next character without advancing
 */
static inline char peek_next(LexerState* state) {
  if (state->pos + 1 >= state->length) {
    return '\0';
  }
  return state->content[state->pos + 1];
}

/**
 * Advance to next character
 */
static inline void advance(LexerState* state) {
  if (state->pos < state->length) {
    state->pos++;
  }
}

/**
 * Skip single-line comment (//)
 */
static void skip_line_comment(LexerState* state) {
  // Already at //, skip to end of line
  while (peek(state) != '\0' && peek(state) != '\n') {
    advance(state);
  }
}

/**
 * Skip multi-line comment (/* *\/)
 */
static void skip_block_comment(LexerState* state) {
  // Already at /*, skip to *\/
  while (peek(state) != '\0') {
    if (peek(state) == '*' && peek_next(state) == '/') {
      advance(state);  // skip *
      advance(state);  // skip /
      return;
    }
    advance(state);
  }
}

/**
 * Skip string literal (single, double, or template)
 */
static void skip_string(LexerState* state, char quote) {
  advance(state);  // skip opening quote

  while (peek(state) != '\0') {
    char c = peek(state);

    // Handle escape sequences
    if (c == '\\') {
      advance(state);  // skip backslash
      if (peek(state) != '\0') {
        advance(state);  // skip escaped char
      }
      continue;
    }

    // Check for closing quote
    if (c == quote) {
      advance(state);  // skip closing quote
      return;
    }

    // For template literals, handle nested ${}
    if (quote == '`' && c == '$' && peek_next(state) == '{') {
      advance(state);  // skip $
      advance(state);  // skip {

      // Skip until matching }
      int depth = 1;
      while (peek(state) != '\0' && depth > 0) {
        c = peek(state);
        if (c == '{') {
          depth++;
        } else if (c == '}') {
          depth--;
        } else if (c == '"' || c == '\'' || c == '`') {
          skip_string(state, c);
          continue;
        }
        advance(state);
      }
      continue;
    }

    advance(state);
  }
}

/**
 * Skip whitespace and comments
 */
static void skip_whitespace_and_comments(LexerState* state) {
  while (true) {
    char c = peek(state);

    // Skip whitespace
    if (is_whitespace(c)) {
      advance(state);
      continue;
    }

    // Skip comments
    if (c == '/' && peek_next(state) == '/') {
      skip_line_comment(state);
      continue;
    }

    if (c == '/' && peek_next(state) == '*') {
      advance(state);  // skip /
      advance(state);  // skip *
      skip_block_comment(state);
      continue;
    }

    break;
  }
}

/**
 * Check if keyword matches at current position
 * Returns true if match and advances position
 */
static bool match_keyword(LexerState* state, const char* keyword) {
  size_t kw_len = strlen(keyword);

  // Check if we have enough characters left
  if (state->pos + kw_len > state->length) {
    return false;
  }

  // Check if keyword matches
  if (strncmp(&state->content[state->pos], keyword, kw_len) != 0) {
    return false;
  }

  // Check that keyword is not part of a longer identifier
  if (state->pos + kw_len < state->length) {
    char next_char = state->content[state->pos + kw_len];
    if (is_identifier_part(next_char)) {
      return false;
    }
  }

  // Match! Advance position
  state->pos += kw_len;
  return true;
}

/**
 * Analyze content for module patterns (core scanning logic)
 * Returns immediately when ESM pattern is found for performance.
 */
static JSRT_ModuleFormat analyze_content_range(const char* content, size_t start, size_t end) {
  LexerState state = {
      .content = content, .length = end, .pos = start, .has_esm_pattern = false, .has_cjs_pattern = false};

  while (state.pos < state.length) {
    skip_whitespace_and_comments(&state);

    char c = peek(&state);
    if (c == '\0') {
      break;
    }

    // Skip string literals
    if (c == '"' || c == '\'' || c == '`') {
      skip_string(&state, c);
      continue;
    }

    // Check for ESM keywords: import, export.
    // `import(` is a dynamic-import expression valid in BOTH CommonJS and
    // ESM (Babel uses it for lazy chunks in CJS output). It must NOT be
    // treated as a static ESM marker, else CJS with import() is misloaded
    // as ESM and fails with "exports is not defined".
    if (match_keyword(&state, "import")) {
      skip_whitespace_and_comments(&state);
      char next = peek(&state);
      if (next == '(') {
        state.pos--;  // leave '(' for next iteration; not an ESM marker
        continue;
      }
      if (next == '.' || next == '"' || next == '\'' ||
          next == '{' || next == '*' || is_identifier_start(next)) {
        MODULE_DEBUG_DETECTOR("Found 'import' keyword (ESM)");
        return JSRT_MODULE_FORMAT_ESM;
      }
      continue;
    }

    if (match_keyword(&state, "export")) {
      skip_whitespace_and_comments(&state);
      char next = peek(&state);
      if (next == '{' || next == '*' || is_identifier_start(next)) {
        MODULE_DEBUG_DETECTOR("Found 'export' keyword (ESM)");
        return JSRT_MODULE_FORMAT_ESM;
      }
      continue;
    }

    // Check for CommonJS patterns: require(, module.exports, exports.
    if (match_keyword(&state, "require")) {
      skip_whitespace_and_comments(&state);
      if (peek(&state) == '(') {
        MODULE_DEBUG_DETECTOR("Found 'require(' pattern");
        state.has_cjs_pattern = true;
      }
      continue;
    }

    // Check for UMD pattern: typeof exports, typeof define, typeof module
    if (match_keyword(&state, "typeof")) {
      skip_whitespace_and_comments(&state);
      if (match_keyword(&state, "exports") || match_keyword(&state, "define") || match_keyword(&state, "module")) {
        MODULE_DEBUG_DETECTOR("Found UMD pattern (typeof exports/define/module)");
        state.has_umd_pattern = true;
      }
      continue;
    }

    if (match_keyword(&state, "module")) {
      skip_whitespace_and_comments(&state);
      if (peek(&state) == '.') {
        advance(&state);  // skip .
        if (match_keyword(&state, "exports")) {
          MODULE_DEBUG_DETECTOR("Found 'module.exports' pattern");
          state.has_cjs_pattern = true;
        }
      }
      continue;
    }

    if (match_keyword(&state, "exports")) {
      skip_whitespace_and_comments(&state);
      if (peek(&state) == '.') {
        MODULE_DEBUG_DETECTOR("Found 'exports.' pattern");
        state.has_cjs_pattern = true;
      }
      continue;
    }

    // Not a keyword we care about, skip this character
    advance(&state);
  }

  if (state.has_cjs_pattern) {
    return JSRT_MODULE_FORMAT_COMMONJS;
  }
  return JSRT_MODULE_FORMAT_UNKNOWN;
}

/**
 * Analyze content for module patterns
 */
JSRT_ModuleFormat jsrt_analyze_content_format(const char* content, size_t length) {
  if (!content || length == 0) {
    MODULE_DEBUG_DETECTOR("No content to analyze");
    return JSRT_MODULE_FORMAT_UNKNOWN;
  }

  MODULE_DEBUG_DETECTOR("Analyzing content (%zu bytes)", length);

  /* For very large files, scan head and tail to avoid timeouts */
  const size_t MAX_SCAN = 524288; /* 512KB */
  if (length > MAX_SCAN * 2) {
    /* Scan the head */
    JSRT_ModuleFormat head_format = analyze_content_range(content, 0, MAX_SCAN);
    if (head_format == JSRT_MODULE_FORMAT_ESM) return JSRT_MODULE_FORMAT_ESM;

    /* Find start of a line in the tail to avoid cutting strings */
    size_t tail_start = length - MAX_SCAN;
    while (tail_start > 0 && content[tail_start - 1] != '\n') tail_start++;

    /* Scan the tail */
    JSRT_ModuleFormat tail_format = analyze_content_range(content, tail_start, length);
    if (tail_format == JSRT_MODULE_FORMAT_ESM) return JSRT_MODULE_FORMAT_ESM;

    /* If either found CJS, return CJS */
    if (head_format == JSRT_MODULE_FORMAT_COMMONJS || tail_format == JSRT_MODULE_FORMAT_COMMONJS) {
      MODULE_DEBUG_DETECTOR("Content analysis result: CommonJS (require/module.exports found)");
      return JSRT_MODULE_FORMAT_COMMONJS;
    }

    MODULE_DEBUG_DETECTOR("Content analysis result: Unknown (no patterns found in head/tail)");
    return JSRT_MODULE_FORMAT_UNKNOWN;
  }

  /* Normal scan for smaller files */
  return analyze_content_range(content, 0, length);
}
