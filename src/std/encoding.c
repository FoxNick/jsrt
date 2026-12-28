#include "encoding.h"
#include "../util/jsutils.h"

#include <ctype.h>
#include <quickjs.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "../util/dbuf.h"
#include "../util/debug.h"
#include "encoding_tables.h"

// Encoding labels table for WPT compatibility
// Based on https://encoding.spec.whatwg.org/encodings.json
static const struct {
  const char* name;
  const char* canonical;
} encodings_table[] = {
    // UTF-8 (The Encoding)
    {"unicode-1-1-utf-8", "utf-8"},
    {"unicode11utf8", "utf-8"},
    {"unicode20utf8", "utf-8"},
    {"utf-8", "utf-8"},
    {"utf8", "utf-8"},
    {"x-unicode20utf8", "utf-8"},

    // Legacy single-byte encodings
    {"866", "ibm866"},
    {"cp866", "ibm866"},
    {"csibm866", "ibm866"},
    {"ibm866", "ibm866"},

    {"csisolatin2", "iso-8859-2"},
    {"iso-8859-2", "iso-8859-2"},
    {"iso-ir-101", "iso-8859-2"},
    {"iso8859-2", "iso-8859-2"},
    {"iso88592", "iso-8859-2"},
    {"iso_8859-2", "iso-8859-2"},
    {"iso_8859-2:1987", "iso-8859-2"},
    {"l2", "iso-8859-2"},
    {"latin2", "iso-8859-2"},

    {"ansi_x3.4-1968", "windows-1252"},
    {"ascii", "windows-1252"},
    {"cp1252", "windows-1252"},
    {"cp819", "windows-1252"},
    {"csisolatin1", "windows-1252"},
    {"ibm819", "windows-1252"},
    {"iso-8859-1", "windows-1252"},
    {"iso-ir-100", "windows-1252"},
    {"iso8859-1", "windows-1252"},
    {"iso88591", "windows-1252"},
    {"iso_8859-1", "windows-1252"},
    {"iso_8859-1:1987", "windows-1252"},
    {"l1", "windows-1252"},
    {"latin1", "windows-1252"},
    {"us-ascii", "windows-1252"},
    {"windows-1252", "windows-1252"},
    {"x-cp1252", "windows-1252"},

    // Additional ISO-8859 encodings
    {"csisolatin3", "iso-8859-3"},
    {"iso-8859-3", "iso-8859-3"},
    {"iso-ir-109", "iso-8859-3"},
    {"iso8859-3", "iso-8859-3"},
    {"iso88593", "iso-8859-3"},
    {"iso_8859-3", "iso-8859-3"},
    {"iso_8859-3:1988", "iso-8859-3"},
    {"l3", "iso-8859-3"},
    {"latin3", "iso-8859-3"},

    {"csisolatin4", "iso-8859-4"},
    {"iso-8859-4", "iso-8859-4"},
    {"iso-ir-110", "iso-8859-4"},
    {"iso8859-4", "iso-8859-4"},
    {"iso88594", "iso-8859-4"},
    {"iso_8859-4", "iso-8859-4"},
    {"iso_8859-4:1988", "iso-8859-4"},
    {"l4", "iso-8859-4"},
    {"latin4", "iso-8859-4"},

    // Legacy UTF-16 encodings
    {"csunicode", "utf-16le"},
    {"iso-10646-ucs-2", "utf-16le"},
    {"ucs-2", "utf-16le"},
    {"unicode", "utf-16le"},
    {"unicodefeff", "utf-16le"},
    {"utf-16", "utf-16le"},
    {"utf-16le", "utf-16le"},

    {"unicodefffe", "utf-16be"},
    {"utf-16be", "utf-16be"},

    // Additional ISO-8859 encodings
    {"csisolatincyrillic", "iso-8859-5"},
    {"cyrillic", "iso-8859-5"},
    {"iso-8859-5", "iso-8859-5"},
    {"iso-ir-144", "iso-8859-5"},
    {"iso8859-5", "iso-8859-5"},
    {"iso88595", "iso-8859-5"},
    {"iso_8859-5", "iso-8859-5"},
    {"iso_8859-5:1988", "iso-8859-5"},

    // ISO-8859-6 (Arabic)
    {"arabic", "iso-8859-6"},
    {"asmo-708", "iso-8859-6"},
    {"csiso88596e", "iso-8859-6"},
    {"csiso88596i", "iso-8859-6"},
    {"csisolatinarabic", "iso-8859-6"},
    {"ecma-114", "iso-8859-6"},
    {"iso-8859-6", "iso-8859-6"},
    {"iso-8859-6-e", "iso-8859-6"},
    {"iso-8859-6-i", "iso-8859-6"},
    {"iso-ir-127", "iso-8859-6"},
    {"iso8859-6", "iso-8859-6"},
    {"iso88596", "iso-8859-6"},
    {"iso_8859-6", "iso-8859-6"},
    {"iso_8859-6:1987", "iso-8859-6"},

    // ISO-8859-7 (Greek)
    {"csisolatingreek", "iso-8859-7"},
    {"ecma-118", "iso-8859-7"},
    {"elot_928", "iso-8859-7"},
    {"greek", "iso-8859-7"},
    {"greek8", "iso-8859-7"},
    {"iso-8859-7", "iso-8859-7"},
    {"iso-ir-126", "iso-8859-7"},
    {"iso8859-7", "iso-8859-7"},
    {"iso88597", "iso-8859-7"},
    {"iso_8859-7", "iso-8859-7"},
    {"iso_8859-7:1987", "iso-8859-7"},
    {"sun_eu_greek", "iso-8859-7"},

    // ISO-8859-8 (Hebrew)
    {"csiso88598e", "iso-8859-8"},
    {"csiso88598i", "iso-8859-8-i"},
    {"csisolatinhebrew", "iso-8859-8"},
    {"hebrew", "iso-8859-8"},
    {"iso-8859-8", "iso-8859-8"},
    {"iso-8859-8-e", "iso-8859-8"},
    {"iso-8859-8-i", "iso-8859-8-i"},
    {"iso-ir-138", "iso-8859-8"},
    {"iso8859-8", "iso-8859-8"},
    {"iso88598", "iso-8859-8"},
    {"iso_8859-8", "iso-8859-8"},
    {"iso_8859-8:1988", "iso-8859-8"},
    {"logical", "iso-8859-8-i"},
    {"visual", "iso-8859-8"},

    // ISO-8859-10 (Latin-6)
    {"csisolatin6", "iso-8859-10"},
    {"iso-8859-10", "iso-8859-10"},
    {"iso-ir-157", "iso-8859-10"},
    {"iso8859-10", "iso-8859-10"},
    {"iso885910", "iso-8859-10"},
    {"l6", "iso-8859-10"},
    {"latin6", "iso-8859-10"},

    // ISO-8859-13 (Latin-7)
    {"iso-8859-13", "iso-8859-13"},
    {"iso-ir-179", "iso-8859-13"},
    {"iso8859-13", "iso-8859-13"},
    {"iso885913", "iso-8859-13"},
    {"l7", "iso-8859-13"},
    {"latin7", "iso-8859-13"},

    // ISO-8859-14 (Latin-8)
    {"iso-8859-14", "iso-8859-14"},
    {"iso-ir-199", "iso-8859-14"},
    {"iso8859-14", "iso-8859-14"},
    {"iso885914", "iso-8859-14"},
    {"l8", "iso-8859-14"},
    {"latin8", "iso-8859-14"},

    // ISO-8859-15 (Latin-9)
    {"csisolatin9", "iso-8859-15"},
    {"iso-8859-15", "iso-8859-15"},
    {"iso-ir-203", "iso-8859-15"},
    {"iso8859-15", "iso-8859-15"},
    {"iso885915", "iso-8859-15"},
    {"iso_8859-15", "iso-8859-15"},
    {"l9", "iso-8859-15"},
    {"latin9", "iso-8859-15"},

    // ISO-8859-16 (Latin-10)
    {"iso-8859-16", "iso-8859-16"},
    {"iso-ir-226", "iso-8859-16"},
    {"iso8859-16", "iso-8859-16"},
    {"iso885916", "iso-8859-16"},
    {"l10", "iso-8859-16"},
    {"latin10", "iso-8859-16"},

    // KOI8-R (Russian)
    {"cskoi8r", "koi8-r"},
    {"koi", "koi8-r"},
    {"koi8", "koi8-r"},
    {"koi8-r", "koi8-r"},
    {"koi8_r", "koi8-r"},

    // KOI8-U (Ukrainian)
    {"koi8-ru", "koi8-u"},
    {"koi8-u", "koi8-u"},

    // Macintosh (Mac OS Roman)
    {"csmacintosh", "macintosh"},
    {"mac", "macintosh"},
    {"macintosh", "macintosh"},
    {"macroman", "macintosh"},
    {"x-mac-roman", "macintosh"},

    // Mac Cyrillic
    {"x-mac-cyrillic", "x-mac-cyrillic"},
    {"x-mac-ukrainian", "x-mac-cyrillic"},

    // Windows-874 (Thai)
    {"dos-874", "windows-874"},
    {"iso-8859-11", "windows-874"},
    {"iso8859-11", "windows-874"},
    {"iso885911", "windows-874"},
    {"tis-620", "windows-874"},
    {"windows-874", "windows-874"},

    // Windows-1250 (Central European)
    {"cp1250", "windows-1250"},
    {"windows-1250", "windows-1250"},
    {"x-cp1250", "windows-1250"},

    // Windows-1251 (Cyrillic)
    {"cp1251", "windows-1251"},
    {"windows-1251", "windows-1251"},
    {"x-cp1251", "windows-1251"},

    // Windows-1252 (Western European)
    {"ansi_x3.4-1968", "windows-1252"},
    {"ascii", "windows-1252"},
    {"cp1252", "windows-1252"},
    {"cp819", "windows-1252"},
    {"csisolatin1", "windows-1252"},
    {"ibm819", "windows-1252"},
    {"iso-8859-1", "windows-1252"},
    {"iso-ir-100", "windows-1252"},
    {"iso8859-1", "windows-1252"},
    {"iso88591", "windows-1252"},
    {"iso_8859-1", "windows-1252"},
    {"iso_8859-1:1987", "windows-1252"},
    {"l1", "windows-1252"},
    {"latin1", "windows-1252"},
    {"us-ascii", "windows-1252"},
    {"windows-1252", "windows-1252"},
    {"x-cp1252", "windows-1252"},

    // Windows-1253 (Greek)
    {"cp1253", "windows-1253"},
    {"windows-1253", "windows-1253"},
    {"x-cp1253", "windows-1253"},

    // Windows-1254 (Turkish)
    {"cp1254", "windows-1254"},
    {"csisolatin5", "windows-1254"},
    {"iso-8859-9", "windows-1254"},
    {"iso-ir-148", "windows-1254"},
    {"iso8859-9", "windows-1254"},
    {"iso88599", "windows-1254"},
    {"iso_8859-9", "windows-1254"},
    {"iso_8859-9:1989", "windows-1254"},
    {"l5", "windows-1254"},
    {"latin5", "windows-1254"},
    {"windows-1254", "windows-1254"},
    {"x-cp1254", "windows-1254"},

    // Windows-1255 (Hebrew)
    {"cp1255", "windows-1255"},
    {"windows-1255", "windows-1255"},
    {"x-cp1255", "windows-1255"},

    // Windows-1256 (Arabic)
    {"cp1256", "windows-1256"},
    {"windows-1256", "windows-1256"},
    {"x-cp1256", "windows-1256"},

    // Windows-1257 (Baltic)
    {"cp1257", "windows-1257"},
    {"windows-1257", "windows-1257"},
    {"x-cp1257", "windows-1257"},

    // Windows-1258 (Vietnamese)
    {"cp1258", "windows-1258"},
    {"windows-1258", "windows-1258"},
    {"x-cp1258", "windows-1258"},

    // Legacy multi-byte Chinese (simplified) encodings - GBK
    {"chinese", "GBK"},
    {"csgb2312", "GBK"},
    {"csiso58gb231280", "GBK"},
    {"gb2312", "GBK"},
    {"gb_2312", "GBK"},
    {"gb_2312-80", "GBK"},
    {"gbk", "GBK"},
    {"iso-ir-58", "GBK"},
    {"x-gbk", "GBK"},

    // GB18030
    {"gb18030", "gb18030"},

    // Legacy multi-byte Chinese (traditional) encodings - Big5
    {"big5", "Big5"},
    {"big5-hkscs", "Big5"},
    {"cn-big5", "Big5"},
    {"csbig5", "Big5"},
    {"x-x-big5", "Big5"},

    // Legacy multi-byte Japanese encodings - EUC-JP
    {"cseucpkdfmtjapanese", "EUC-JP"},
    {"euc-jp", "EUC-JP"},
    {"x-euc-jp", "EUC-JP"},

    // ISO-2022-JP
    {"csiso2022jp", "ISO-2022-JP"},
    {"iso-2022-jp", "ISO-2022-JP"},

    // Shift_JIS
    {"csshiftjis", "Shift_JIS"},
    {"ms932", "Shift_JIS"},
    {"ms_kanji", "Shift_JIS"},
    {"shift-jis", "Shift_JIS"},
    {"shift_jis", "Shift_JIS"},
    {"sjis", "Shift_JIS"},
    {"windows-31j", "Shift_JIS"},
    {"x-sjis", "Shift_JIS"},

    // Legacy multi-byte Korean encodings - EUC-KR
    {"cseuckr", "EUC-KR"},
    {"csksc56011987", "EUC-KR"},
    {"euc-kr", "EUC-KR"},
    {"iso-ir-149", "EUC-KR"},
    {"korean", "EUC-KR"},
    {"ks_c_5601-1987", "EUC-KR"},
    {"ks_c_5601-1989", "EUC-KR"},
    {"ksc5601", "EUC-KR"},
    {"ksc_5601", "EUC-KR"},
    {"windows-949", "EUC-KR"},

    // Legacy miscellaneous encodings - Replacement encodings
    {"csiso2022kr", "replacement"},
    {"hz-gb-2312", "replacement"},
    {"iso-2022-cn", "replacement"},
    {"iso-2022-cn-ext", "replacement"},
    {"iso-2022-kr", "replacement"},
    {"replacement", "replacement"},

    // UTF-16BE
    {"unicodefffe", "UTF-16BE"},
    {"utf-16be", "UTF-16BE"},

    // UTF-16LE
    {"csunicode", "UTF-16LE"},
    {"iso-10646-ucs-2", "UTF-16LE"},
    {"ucs-2", "UTF-16LE"},
    {"unicode", "UTF-16LE"},
    {"unicodefeff", "UTF-16LE"},
    {"utf-16", "UTF-16LE"},
    {"utf-16le", "UTF-16LE"},

    // x-user-defined
    {"x-user-defined", "x-user-defined"},

    // Note: For server runtimes like jsrt, single-byte labels are normalized to
    // their canonical names but they still fall back to UTF-8 replacement
    // behaviour. Multi-byte WHATWG encodings are decoded by the dedicated
    // decoder below using the locked Encoding Standard index tables.
    {NULL, NULL}  // Sentinel
};

// Helper function to normalize encoding labels
static char* normalize_encoding_label(const char* label) {
  if (!label)
    return NULL;

  size_t len = strlen(label);
  char* normalized = malloc(len + 1);
  if (!normalized)
    return NULL;

  // Remove leading/trailing whitespace and convert to lowercase
  const char* start = label;
  const char* end = label + len - 1;

  // Skip leading whitespace
  while (*start && (*start == ' ' || *start == '\t' || *start == '\n' || *start == '\f' || *start == '\r')) {
    start++;
  }

  // Skip trailing whitespace
  while (end > start && (*end == ' ' || *end == '\t' || *end == '\n' || *end == '\f' || *end == '\r')) {
    end--;
  }

  // Copy and convert to lowercase
  size_t normalized_len = end - start + 1;
  for (size_t i = 0; i < normalized_len; i++) {
    normalized[i] = tolower(start[i]);
  }
  normalized[normalized_len] = '\0';

  return normalized;
}

// Get canonical encoding name from label.
// Returns NULL when the label is not a known encoding at all: per the WHATWG
// Encoding Standard, `new TextDecoder('unknown-label')` must throw a RangeError
// instead of silently decoding as UTF-8. Known labels that this runtime does
// not decode yet (e.g. gbk) keep their canonical name and are decoded with
// the UTF-8 replacement behaviour, as before.
static const char* get_canonical_encoding(const char* label) {
  if (!label)
    return "utf-8";

  char* normalized = normalize_encoding_label(label);
  if (!normalized)
    return "utf-8";

  for (size_t i = 0; encodings_table[i].name; i++) {
    if (strcmp(normalized, encodings_table[i].name) == 0) {
      free(normalized);
      return encodings_table[i].canonical;
    }
  }

  free(normalized);

  // Unknown label: report it so the caller can throw a RangeError.
  return NULL;
}

// UTF-8 validation function with overlong sequence detection
static int validate_utf8_sequence(const uint8_t* data, size_t len, const uint8_t** next) {
  if (len == 0) {
    *next = data;
    return -1;
  }

  uint8_t c = data[0];

  if (c < 0x80) {
    // ASCII character
    *next = data + 1;
    return c;
  }

  // Invalid start bytes
  if (c == 0xFE || c == 0xFF || (c >= 0xF8 && c <= 0xFD)) {
    *next = data;
    return -1;
  }

  if ((c & 0xE0) == 0xC0) {
    // 2-byte sequence
    if (len < 2) {
      *next = data;
      return -1;
    }
    if ((data[1] & 0xC0) != 0x80) {
      *next = data;
      return -1;
    }

    uint32_t codepoint = ((c & 0x1F) << 6) | (data[1] & 0x3F);

    // Check for overlong encoding: 2-byte sequences must encode >= U+0080
    if (codepoint < 0x80) {
      *next = data;
      return -1;  // Overlong sequence
    }

    *next = data + 2;
    return codepoint;
  }

  if ((c & 0xF0) == 0xE0) {
    // 3-byte sequence
    if (len < 3) {
      *next = data;
      return -1;
    }
    if ((data[1] & 0xC0) != 0x80 || (data[2] & 0xC0) != 0x80) {
      *next = data;
      return -1;
    }

    uint32_t codepoint = ((c & 0x0F) << 12) | ((data[1] & 0x3F) << 6) | (data[2] & 0x3F);

    // Check for overlong encoding: 3-byte sequences must encode >= U+0800
    if (codepoint < 0x800) {
      *next = data;
      return -1;  // Overlong sequence
    }

    // Check for UTF-16 surrogates (U+D800 to U+DFFF)
    if (codepoint >= 0xD800 && codepoint <= 0xDFFF) {
      *next = data;
      return -1;  // Surrogates not allowed in UTF-8
    }

    *next = data + 3;
    return codepoint;
  }

  if ((c & 0xF8) == 0xF0) {
    // 4-byte sequence
    if (len < 4) {
      *next = data;
      return -1;
    }
    if ((data[1] & 0xC0) != 0x80 || (data[2] & 0xC0) != 0x80 || (data[3] & 0xC0) != 0x80) {
      *next = data;
      return -1;
    }

    uint32_t codepoint = ((c & 0x07) << 18) | ((data[1] & 0x3F) << 12) | ((data[2] & 0x3F) << 6) | (data[3] & 0x3F);

    // Check for overlong encoding: 4-byte sequences must encode >= U+10000
    if (codepoint < 0x10000) {
      *next = data;
      return -1;  // Overlong sequence
    }

    // Check for codepoints beyond Unicode range (> U+10FFFF)
    if (codepoint > 0x10FFFF) {
      *next = data;
      return -1;  // Beyond Unicode range
    }

    *next = data + 4;
    return codepoint;
  }

  *next = data;
  return -1;  // Invalid start byte
}

// Forward declare class IDs so they can be used in finalizers
static __thread JSClassID JSRT_TextEncoderClassID;
static __thread JSClassID JSRT_TextDecoderClassID;

// TextEncoder implementation
typedef struct {
  const char* encoding;
} JSRT_TextEncoder;

static void JSRT_TextEncoderFinalize(JSRuntime* rt, JSValue val) {
  JSRT_TextEncoder* encoder = JS_GetOpaque(val, JSRT_TextEncoderClassID);
  if (encoder) {
    free(encoder);
  }
}

static JSClassDef JSRT_TextEncoderClass = {
    .class_name = "TextEncoder",
    .finalizer = JSRT_TextEncoderFinalize,
};

static JSValue JSRT_TextEncoderConstructor(JSContext* ctx, JSValueConst new_target, int argc, JSValueConst* argv) {
  JSValue obj;
  JSRT_TextEncoder* encoder;

  encoder = malloc(sizeof(JSRT_TextEncoder));
  if (!encoder) {
    return JS_EXCEPTION;
  }

  encoder->encoding = "utf-8";  // Only UTF-8 supported for now

  obj = JS_NewObjectClass(ctx, JSRT_TextEncoderClassID);
  if (JS_IsException(obj)) {
    free(encoder);
    return JS_EXCEPTION;
  }

  JS_SetOpaque(obj, encoder);

  // Set encoding property
  JS_DefinePropertyValueStr(ctx, obj, "encoding", JS_NewString(ctx, "utf-8"), JS_PROP_C_W_E);

  return obj;
}

// Helper function for surrogate handling - converts JSValue string to UTF-8 with surrogate replacement
char* JSRT_StringToUTF8WithSurrogateReplacement(JSContext* ctx, JSValue string_val, size_t* output_len) {
  // Get string as CESU-8 bytes to detect surrogates
  size_t input_len;
  const char* input = JS_ToCStringLen2(ctx, &input_len, string_val, 1);  // cesu8=1
  if (!input) {
    return NULL;
  }

  // Process CESU-8 input, replacing surrogate sequences with U+FFFD
  size_t output_capacity = input_len * 2;
  uint8_t* output = malloc(output_capacity);
  if (!output) {
    JS_FreeCString(ctx, input);
    return NULL;
  }

  size_t processed_len = 0;
  size_t i = 0;

  while (i < input_len) {
    uint8_t b1 = (uint8_t)input[i];

    if (b1 < 0x80) {
      // ASCII - copy as-is
      output[processed_len++] = b1;
      i++;
    } else if ((b1 & 0xE0) == 0xC0) {
      // 2-byte UTF-8 - copy as-is (no surrogates here)
      if (i + 1 < input_len) {
        output[processed_len++] = b1;
        output[processed_len++] = (uint8_t)input[i + 1];
        i += 2;
      } else {
        i++;
      }
    } else if ((b1 & 0xF0) == 0xE0) {
      // 3-byte UTF-8 - check for surrogates (0xED 0xA0-0xAF or 0xED 0xB0-0xBF)
      if (i + 2 < input_len) {
        uint8_t b2 = (uint8_t)input[i + 1];
        uint8_t b3 = (uint8_t)input[i + 2];

        // Check if this is a surrogate in CESU-8
        if (b1 == 0xED && (b2 & 0xF0) == 0xA0) {
          // This is a high surrogate (0xED 0xA0-0xAF)
          // Check if followed by a low surrogate (0xED 0xB0-0xBF)
          if (i + 5 < input_len && (uint8_t)input[i + 3] == 0xED && ((uint8_t)input[i + 4] & 0xF0) == 0xB0) {
            // Valid surrogate pair - decode to proper UTF-8
            uint16_t high = 0xD800 | ((b2 & 0x0F) << 6) | (b3 & 0x3F);
            uint16_t low = 0xDC00 | (((uint8_t)input[i + 4] & 0x0F) << 6) | ((uint8_t)input[i + 5] & 0x3F);
            uint32_t codepoint = 0x10000 + ((high & 0x3FF) << 10) + (low & 0x3FF);

            // Encode as 4-byte UTF-8
            output[processed_len++] = 0xF0 | (codepoint >> 18);
            output[processed_len++] = 0x80 | ((codepoint >> 12) & 0x3F);
            output[processed_len++] = 0x80 | ((codepoint >> 6) & 0x3F);
            output[processed_len++] = 0x80 | (codepoint & 0x3F);
            i += 6;  // Skip both surrogate sequences
            continue;
          } else {
            // Lone high surrogate - replace with U+FFFD
            output[processed_len++] = 0xEF;
            output[processed_len++] = 0xBF;
            output[processed_len++] = 0xBD;
          }
        } else if (b1 == 0xED && (b2 & 0xF0) == 0xB0) {
          // This is a low surrogate without preceding high surrogate - replace with U+FFFD
          output[processed_len++] = 0xEF;
          output[processed_len++] = 0xBF;
          output[processed_len++] = 0xBD;
        } else {
          // Regular 3-byte character - copy as-is
          output[processed_len++] = b1;
          output[processed_len++] = b2;
          output[processed_len++] = b3;
        }
        i += 3;
      } else {
        i++;
      }
    } else if ((b1 & 0xF8) == 0xF0) {
      // 4-byte UTF-8 - copy as-is (already proper UTF-8)
      if (i + 3 < input_len) {
        output[processed_len++] = b1;
        output[processed_len++] = (uint8_t)input[i + 1];
        output[processed_len++] = (uint8_t)input[i + 2];
        output[processed_len++] = (uint8_t)input[i + 3];
        i += 4;
      } else {
        i++;
      }
    } else {
      // Invalid byte - skip
      i++;
    }
  }

  JS_FreeCString(ctx, input);

  // Null-terminate the result
  output[processed_len] = '\0';
  *output_len = processed_len;

  return (char*)output;
}

static JSValue JSRT_TextEncoderEncode(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_TextEncoder* encoder = JS_GetOpaque2(ctx, this_val, JSRT_TextEncoderClassID);
  if (!encoder) {
    return JS_EXCEPTION;
  }

  // Handle default case (no argument or undefined)
  if (argc == 0 || JS_IsUndefined(argv[0])) {
    JSValue array_buffer = JS_NewArrayBufferCopy(ctx, NULL, 0);
    if (JS_IsException(array_buffer)) {
      return JS_EXCEPTION;
    }

    JSValue global = JS_GetGlobalObject(ctx);
    JSValue uint8_array_ctor = JS_GetPropertyStr(ctx, global, "Uint8Array");
    JSValue uint8_array = JS_CallConstructor(ctx, uint8_array_ctor, 1, &array_buffer);
    JS_FreeValue(ctx, uint8_array_ctor);
    JS_FreeValue(ctx, global);
    JS_FreeValue(ctx, array_buffer);
    return uint8_array;
  }

  // Convert to string first if needed
  JSValue string_val = JS_ToString(ctx, argv[0]);
  if (JS_IsException(string_val)) {
    return JS_EXCEPTION;
  }

  // Get string as CESU-8 bytes to detect surrogates
  size_t input_len;
  const char* input = JS_ToCStringLen2(ctx, &input_len, string_val, 1);  // cesu8=1
  if (!input) {
    JS_FreeValue(ctx, string_val);
    return JS_EXCEPTION;
  }

  // Process CESU-8 input, replacing surrogate sequences with U+FFFD
  size_t output_capacity = input_len * 2;
  uint8_t* output = malloc(output_capacity);
  if (!output) {
    JS_FreeCString(ctx, input);
    JS_FreeValue(ctx, string_val);
    return JS_EXCEPTION;
  }

  size_t output_len = 0;
  size_t i = 0;

  while (i < input_len) {
    uint8_t b1 = (uint8_t)input[i];

    if (b1 < 0x80) {
      // ASCII - copy as-is
      output[output_len++] = b1;
      i++;
    } else if ((b1 & 0xE0) == 0xC0) {
      // 2-byte UTF-8 - copy as-is (no surrogates here)
      if (i + 1 < input_len) {
        output[output_len++] = b1;
        output[output_len++] = (uint8_t)input[i + 1];
        i += 2;
      } else {
        i++;
      }
    } else if ((b1 & 0xF0) == 0xE0) {
      // 3-byte UTF-8 - check for surrogates (0xED 0xA0-0xAF or 0xED 0xB0-0xBF)
      if (i + 2 < input_len) {
        uint8_t b2 = (uint8_t)input[i + 1];
        uint8_t b3 = (uint8_t)input[i + 2];

        // Check if this is a surrogate in CESU-8
        if (b1 == 0xED && (b2 & 0xF0) == 0xA0) {
          // This is a high surrogate (0xED 0xA0-0xAF)
          // Check if followed by a low surrogate (0xED 0xB0-0xBF)
          if (i + 5 < input_len && (uint8_t)input[i + 3] == 0xED && ((uint8_t)input[i + 4] & 0xF0) == 0xB0) {
            // Valid surrogate pair - decode to proper UTF-8
            uint16_t high = 0xD800 | ((b2 & 0x0F) << 6) | (b3 & 0x3F);
            uint16_t low = 0xDC00 | (((uint8_t)input[i + 4] & 0x0F) << 6) | ((uint8_t)input[i + 5] & 0x3F);
            uint32_t codepoint = 0x10000 + ((high & 0x3FF) << 10) + (low & 0x3FF);

            // Encode as 4-byte UTF-8
            output[output_len++] = 0xF0 | (codepoint >> 18);
            output[output_len++] = 0x80 | ((codepoint >> 12) & 0x3F);
            output[output_len++] = 0x80 | ((codepoint >> 6) & 0x3F);
            output[output_len++] = 0x80 | (codepoint & 0x3F);
            i += 6;  // Skip both surrogate sequences
            continue;
          } else {
            // Lone high surrogate - replace with U+FFFD
            output[output_len++] = 0xEF;
            output[output_len++] = 0xBF;
            output[output_len++] = 0xBD;
          }
        } else if (b1 == 0xED && (b2 & 0xF0) == 0xB0) {
          // This is a low surrogate without preceding high surrogate - replace with U+FFFD
          output[output_len++] = 0xEF;
          output[output_len++] = 0xBF;
          output[output_len++] = 0xBD;
        } else {
          // Regular 3-byte character - copy as-is
          output[output_len++] = b1;
          output[output_len++] = b2;
          output[output_len++] = b3;
        }
        i += 3;
      } else {
        i++;
      }
    } else if ((b1 & 0xF8) == 0xF0) {
      // 4-byte UTF-8 - copy as-is (already proper UTF-8)
      if (i + 3 < input_len) {
        output[output_len++] = b1;
        output[output_len++] = (uint8_t)input[i + 1];
        output[output_len++] = (uint8_t)input[i + 2];
        output[output_len++] = (uint8_t)input[i + 3];
        i += 4;
      } else {
        i++;
      }
    } else {
      // Invalid byte - skip
      i++;
    }
  }

  // Create Uint8Array with the processed UTF-8 bytes
  JSValue array_buffer = JS_NewArrayBufferCopy(ctx, output, output_len);
  free(output);
  JS_FreeCString(ctx, input);
  JS_FreeValue(ctx, string_val);

  if (JS_IsException(array_buffer)) {
    return JS_EXCEPTION;
  }

  JSValue global = JS_GetGlobalObject(ctx);
  JSValue uint8_array_ctor = JS_GetPropertyStr(ctx, global, "Uint8Array");
  JSValue uint8_array = JS_CallConstructor(ctx, uint8_array_ctor, 1, &array_buffer);
  JS_FreeValue(ctx, uint8_array_ctor);
  JS_FreeValue(ctx, global);
  JS_FreeValue(ctx, array_buffer);

  return uint8_array;
}

static JSValue JSRT_TextEncoderEncodeInto(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_TextEncoder* encoder = JS_GetOpaque2(ctx, this_val, JSRT_TextEncoderClassID);
  if (!encoder) {
    return JS_EXCEPTION;
  }

  if (argc < 2) {
    return JS_ThrowTypeError(ctx, "encodeInto requires 2 arguments");
  }

  // Handle default case (no argument or undefined)
  if (JS_IsUndefined(argv[0])) {
    // Return result object for empty string
    JSValue result = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, result, "read", JS_NewUint32(ctx, 0));
    JS_SetPropertyStr(ctx, result, "written", JS_NewUint32(ctx, 0));
    return result;
  }

  // Convert to string first if needed
  JSValue string_val = JS_ToString(ctx, argv[0]);
  if (JS_IsException(string_val)) {
    return JS_EXCEPTION;
  }

  /*
   * Read the string as UTF-16 code units.
   *
   * encodeInto used to work on CESU-8 bytes, where a surrogate pair is two
   * separate 3-byte sequences. It replaced each of them with U+FFFD, so
   * encodeInto('\u{1F600}') produced six replacement bytes and reported
   * written=6, while encode() produced the correct four UTF-8 bytes. Working
   * on UTF-16 code units lets the surrogate pair be recognised and encoded
   * as one 4-byte sequence, exactly like encode() does.
   */
  size_t str_len = 0;
  const uint16_t* str_data = JS_ToCStringLenUTF16(ctx, &str_len, string_val);
  if (!str_data) {
    JS_FreeValue(ctx, string_val);
    return JS_EXCEPTION;
  }

  /*
   * Get the destination Uint8Array.
   *
   * WHATWG requires the destination to be a Uint8Array (or Uint8ClampedArray)
   * view; anything else is a TypeError. The check was missing, so
   * encodeInto('ab', new Uint16Array(1)) silently wrote two UTF-8 bytes into
   * a 16-bit-element view.
   */
  JSValue destination = argv[1];
  JSTypedArrayEnum dest_type = JS_GetTypedArrayType(destination);
  if (dest_type != JS_TYPED_ARRAY_UINT8 && dest_type != JS_TYPED_ARRAY_UINT8C) {
    JS_FreeCStringUTF16(ctx, str_data);
    JS_FreeValue(ctx, string_val);
    return JS_ThrowTypeError(ctx, "destination must be a Uint8Array");
  }

  size_t byte_offset, dest_byte_length;
  JSValue array_buffer = JS_GetTypedArrayBuffer(ctx, destination, &byte_offset, &dest_byte_length, NULL);
  if (JS_IsException(array_buffer)) {
    JS_FreeCStringUTF16(ctx, str_data);
    JS_FreeValue(ctx, string_val);
    return JS_ThrowTypeError(ctx, "destination must be a Uint8Array");
  }

  uint8_t* dest_buffer = JS_GetArrayBuffer(ctx, &dest_byte_length, array_buffer);
  if (!dest_buffer) {
    JS_FreeCStringUTF16(ctx, str_data);
    JS_FreeValue(ctx, string_val);
    JS_FreeValue(ctx, array_buffer);
    return JS_EXCEPTION;
  }

  /*
   * Encode the UTF-16 input as UTF-8, stopping when the destination is
   * full. `read` counts the UTF-16 code units consumed, `written` the UTF-8
   * bytes produced - the WHATWG TextEncoder.encodeInto contract.
   */
  size_t output_pos = 0;
  size_t code_units_read = 0;
  size_t input_pos = 0;

  while (input_pos < str_len) {
    uint32_t cp = str_data[input_pos];

    if (cp >= 0xD800 && cp <= 0xDBFF) {
      /* High surrogate: pair it with a following low surrogate. */
      if (input_pos + 1 < str_len && str_data[input_pos + 1] >= 0xDC00 &&
          str_data[input_pos + 1] <= 0xDFFF) {
        uint32_t low = str_data[input_pos + 1];
        uint32_t code_point = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
        if (output_pos + 4 > dest_byte_length) {
          break;
        }
        dest_buffer[byte_offset + output_pos++] = (uint8_t)(0xF0 | (code_point >> 18));
        dest_buffer[byte_offset + output_pos++] = (uint8_t)(0x80 | ((code_point >> 12) & 0x3F));
        dest_buffer[byte_offset + output_pos++] = (uint8_t)(0x80 | ((code_point >> 6) & 0x3F));
        dest_buffer[byte_offset + output_pos++] = (uint8_t)(0x80 | (code_point & 0x3F));
        input_pos += 2;
        code_units_read += 2;
        continue;
      }
      /* Lone high surrogate: U+FFFD. */
      if (output_pos + 3 > dest_byte_length) {
        break;
      }
      dest_buffer[byte_offset + output_pos++] = 0xEF;
      dest_buffer[byte_offset + output_pos++] = 0xBF;
      dest_buffer[byte_offset + output_pos++] = 0xBD;
      input_pos += 1;
      code_units_read += 1;
      continue;
    }

    if (cp >= 0xDC00 && cp <= 0xDFFF) {
      /* Lone low surrogate: U+FFFD. */
      if (output_pos + 3 > dest_byte_length) {
        break;
      }
      dest_buffer[byte_offset + output_pos++] = 0xEF;
      dest_buffer[byte_offset + output_pos++] = 0xBF;
      dest_buffer[byte_offset + output_pos++] = 0xBD;
      input_pos += 1;
      code_units_read += 1;
      continue;
    }

    if (cp < 0x80) {
      if (output_pos + 1 > dest_byte_length) {
        break;
      }
      dest_buffer[byte_offset + output_pos++] = (uint8_t)cp;
      input_pos += 1;
      code_units_read += 1;
      continue;
    }

    if (cp < 0x800) {
      if (output_pos + 2 > dest_byte_length) {
        break;
      }
      dest_buffer[byte_offset + output_pos++] = (uint8_t)(0xC0 | (cp >> 6));
      dest_buffer[byte_offset + output_pos++] = (uint8_t)(0x80 | (cp & 0x3F));
      input_pos += 1;
      code_units_read += 1;
      continue;
    }

    /* 3-byte UTF-8. */
    if (output_pos + 3 > dest_byte_length) {
      break;
    }
    dest_buffer[byte_offset + output_pos++] = (uint8_t)(0xE0 | (cp >> 12));
    dest_buffer[byte_offset + output_pos++] = (uint8_t)(0x80 | ((cp >> 6) & 0x3F));
    dest_buffer[byte_offset + output_pos++] = (uint8_t)(0x80 | (cp & 0x3F));
    input_pos += 1;
    code_units_read += 1;
  }

  JS_FreeCStringUTF16(ctx, str_data);
  JS_FreeValue(ctx, string_val);
  JS_FreeValue(ctx, array_buffer);

  // Return result object with read and written properties
  JSValue result = JS_NewObject(ctx);
  JS_SetPropertyStr(ctx, result, "read", JS_NewUint32(ctx, code_units_read));
  JS_SetPropertyStr(ctx, result, "written", JS_NewUint32(ctx, output_pos));

  return result;
}

// TextDecoder implementation
typedef struct {
  const char* encoding;
  bool fatal;
  bool ignore_bom;
  // Stream-mode state: incomplete trailing bytes retained from the previous
  // decode() call (only used when the `stream` option is true).
  uint8_t* incomplete;
  size_t incomplete_len;
  // Whether the BOM has already been sniffed during a streaming decode.
  bool bom_checked;
  // WHATWG multi-byte decoder state (ISO-2022-JP escape state, etc.).
  int iso_state;
  int iso_output_state;
  uint8_t iso_lead;
  bool iso_output_flag;
} JSRT_TextDecoder;

static void JSRT_TextDecoderFinalize(JSRuntime* rt, JSValue val) {
  JSRT_TextDecoder* decoder = JS_GetOpaque(val, JSRT_TextDecoderClassID);
  if (decoder) {
    free(decoder->incomplete);
    free(decoder);
  }
}

static JSClassDef JSRT_TextDecoderClass = {
    .class_name = "TextDecoder",
    .finalizer = JSRT_TextDecoderFinalize,
};

static JSValue JSRT_TextDecoderConstructor(JSContext* ctx, JSValueConst new_target, int argc, JSValueConst* argv) {
  JSValue obj;
  JSRT_TextDecoder* decoder;

  decoder = malloc(sizeof(JSRT_TextDecoder));
  if (!decoder) {
    return JS_EXCEPTION;
  }

  // Parse encoding label if provided
  const char* encoding_label = "utf-8";
  if (argc > 0 && !JS_IsUndefined(argv[0])) {
    encoding_label = JS_ToCString(ctx, argv[0]);
    if (!encoding_label) {
      free(decoder);
      return JS_EXCEPTION;
    }
  }

  // Get canonical encoding name. An unknown label is a RangeError per the
  // WHATWG Encoding Standard (it must not silently decode as UTF-8).
  const char* canonical = get_canonical_encoding(encoding_label);
  if (!canonical) {
    /* Build the message before releasing the CString: the label is still
       owned here and must not be used after JS_FreeCString. */
    JSValue err = JS_ThrowRangeError(ctx, "The encoding label provided ('%s') is invalid",
                                      encoding_label ? encoding_label : "");
    if (argc > 0 && !JS_IsUndefined(argv[0])) {
      JS_FreeCString(ctx, encoding_label);
    }
    free(decoder);
    return err;
  }
  decoder->encoding = canonical;
  decoder->fatal = false;
  decoder->ignore_bom = false;
  decoder->incomplete = NULL;
  decoder->incomplete_len = 0;
  decoder->bom_checked = false;
  decoder->iso_state = 0;
  decoder->iso_output_state = 0;
  decoder->iso_lead = 0;
  decoder->iso_output_flag = false;

  if (argc > 0 && !JS_IsUndefined(argv[0])) {
    JS_FreeCString(ctx, encoding_label);
  }

  // Parse options if provided
  if (argc > 1 && JS_IsObject(argv[1])) {
    JSValue fatal_val = JS_GetPropertyStr(ctx, argv[1], "fatal");
    if (!JS_IsUndefined(fatal_val)) {
      decoder->fatal = JS_ToBool(ctx, fatal_val);
    }
    JS_FreeValue(ctx, fatal_val);

    JSValue ignore_bom_val = JS_GetPropertyStr(ctx, argv[1], "ignoreBOM");
    if (!JS_IsUndefined(ignore_bom_val)) {
      decoder->ignore_bom = JS_ToBool(ctx, ignore_bom_val);
    }
    JS_FreeValue(ctx, ignore_bom_val);
  }

  obj = JS_NewObjectClass(ctx, JSRT_TextDecoderClassID);
  if (JS_IsException(obj)) {
    free(decoder);
    return JS_EXCEPTION;
  }

  JS_SetOpaque(obj, decoder);

  // Set properties - encoding property should be lowercase per WPT tests
  char* lowercase_encoding = strdup(decoder->encoding);
  if (lowercase_encoding) {
    for (char* p = lowercase_encoding; *p; p++) {
      *p = tolower(*p);
    }
    JS_DefinePropertyValueStr(ctx, obj, "encoding", JS_NewString(ctx, lowercase_encoding), JS_PROP_C_W_E);
    free(lowercase_encoding);
  } else {
    JS_DefinePropertyValueStr(ctx, obj, "encoding", JS_NewString(ctx, decoder->encoding), JS_PROP_C_W_E);
  }
  JS_DefinePropertyValueStr(ctx, obj, "fatal", JS_NewBool(ctx, decoder->fatal), JS_PROP_C_W_E);
  JS_DefinePropertyValueStr(ctx, obj, "ignoreBOM", JS_NewBool(ctx, decoder->ignore_bom), JS_PROP_C_W_E);

  return obj;
}

// ---- WHATWG multi-byte decoding (capsid encoding tables) ----
/* Lookup in the locked WHATWG index tables. A 0xD800..0xDFFF sentinel in the
 * Big5 table indexes the astral extension array. */
static int jsrt_multibyte_cp(int table, size_t pointer) {
  const uint16_t* data = NULL;
  size_t length = 0;
  bool big5_astral = false;
  switch (table) {
    case 0: data = kMultibyteIndexGb18030; length = sizeof(kMultibyteIndexGb18030) / sizeof(uint16_t); break;
    case 1: data = kMultibyteIndexBig5; length = sizeof(kMultibyteIndexBig5) / sizeof(uint16_t); big5_astral = true; break;
    case 2: data = kMultibyteIndexJis0208; length = sizeof(kMultibyteIndexJis0208) / sizeof(uint16_t); break;
    case 3: data = kMultibyteIndexJis0212; length = sizeof(kMultibyteIndexJis0212) / sizeof(uint16_t); break;
    case 4: data = kMultibyteIndexEuckr; length = sizeof(kMultibyteIndexEuckr) / sizeof(uint16_t); break;
    default: return -1;
  }
  if (pointer >= length) return -1;
  uint16_t raw = data[pointer];
  if (raw == 0) return -1;
  if (big5_astral && raw >= 0xD800 && raw <= 0xDFFF) {
    size_t idx = raw - 0xD800;
    if (idx >= sizeof(kMultibyteBig5Astral) / sizeof(uint32_t)) return -1;
    return (int)kMultibyteBig5Astral[idx];
  }
  return (int)raw;
}

static int jsrt_gb18030_range_cp(uint32_t pointer) {
  if (pointer > 39419 && pointer < 189000) return -1;
  if (pointer > 1237575) return -1;
  if (pointer == 7457) return 0xE7C7;
  size_t low = 0, high = sizeof(kGb18030Ranges) / sizeof(kGb18030Ranges[0]);
  while (low + 1 < high) {
    size_t mid = (low + high) >> 1;
    if (kGb18030Ranges[mid].pointer <= pointer) low = mid;
    else high = mid;
  }
  return (int)(kGb18030Ranges[low].code_point + (pointer - kGb18030Ranges[low].pointer));
}

static bool jsrt_dbuf_put_cp(DynBuf* out, int cp) {
  uint8_t buf[4];
  size_t n = 0;
  if (cp < 0x80) {
    buf[n++] = (uint8_t)cp;
  } else if (cp < 0x800) {
    buf[n++] = 0xC0 | (cp >> 6);
    buf[n++] = 0x80 | (cp & 0x3F);
  } else if (cp < 0x10000) {
    buf[n++] = 0xE0 | (cp >> 12);
    buf[n++] = 0x80 | ((cp >> 6) & 0x3F);
    buf[n++] = 0x80 | (cp & 0x3F);
  } else {
    buf[n++] = 0xF0 | (cp >> 18);
    buf[n++] = 0x80 | ((cp >> 12) & 0x3F);
    buf[n++] = 0x80 | ((cp >> 6) & 0x3F);
    buf[n++] = 0x80 | (cp & 0x3F);
  }
  return dbuf_put(out, buf, n) == 0;
}

/* WHATWG "error" handling: emit U+FFFD in non-fatal mode, or return -1 in
 * fatal mode. Byte prepending is done by the caller before invoking this. */
static int jsrt_dec_error(JSRT_TextDecoder* decoder, DynBuf* out) {
  if (decoder->fatal) return -1;
  return jsrt_dbuf_put_cp(out, 0xFFFD) ? 0 : -1;
}

#define JSRT_ISO_ASCII 0
#define JSRT_ISO_ROMAN 1
#define JSRT_ISO_KATAKANA 2
#define JSRT_ISO_LEAD 3
#define JSRT_ISO_TRAIL 4
#define JSRT_ISO_ESC_START 5
#define JSRT_ISO_ESC 6

static void jsrt_iso_reset(JSRT_TextDecoder* d) {
  d->iso_state = JSRT_ISO_ASCII;
  d->iso_output_state = JSRT_ISO_ASCII;
  d->iso_lead = 0;
  d->iso_output_flag = false;
}

static int jsrt_decode_multibyte_chunk(JSContext* ctx, JSRT_TextDecoder* decoder,
                                       const uint8_t* bytes, size_t len,
                                       bool stream, DynBuf* out) {
  const char* enc = decoder->encoding;
  bool gb18030 = strcmp(enc, "GBK") == 0 || strcmp(enc, "gb18030") == 0;
  bool big5 = strcmp(enc, "Big5") == 0;
  bool sjis = strcmp(enc, "Shift_JIS") == 0;
  bool euckr = strcmp(enc, "EUC-KR") == 0;
  bool eucjp = strcmp(enc, "EUC-JP") == 0;
  bool iso2022 = strcmp(enc, "ISO-2022-JP") == 0;
  bool userdef = strcmp(enc, "x-user-defined") == 0;

  if (iso2022) {
    /* ISO-2022-JP keeps escape state across stream chunks; EOF (-1) is only
     * processed on the final chunk. */
    for (size_t i = 0; ; ) {
      int byte = i < len ? (int)bytes[i] : -1;
      bool at_eof = (i >= len);
      if (!at_eof) i++;
      int next_state = decoder->iso_state;

      switch (decoder->iso_state) {
        case JSRT_ISO_ASCII:
        case JSRT_ISO_ROMAN:
          if (byte == 0x1B) {
            next_state = JSRT_ISO_ESC_START;
          } else if (byte == -1) {
            goto iso_done;
          } else if (decoder->iso_state == JSRT_ISO_ROMAN && byte == 0x5C) {
            decoder->iso_output_flag = false;
            if (!jsrt_dbuf_put_cp(out, 0x00A5)) return -1;
          } else if (decoder->iso_state == JSRT_ISO_ROMAN && byte == 0x7E) {
            decoder->iso_output_flag = false;
            if (!jsrt_dbuf_put_cp(out, 0x203E)) return -1;
          } else if (byte >= 0 && byte <= 0x7F && byte != 0x0E && byte != 0x0F) {
            decoder->iso_output_flag = false;
            if (!jsrt_dbuf_put_cp(out, byte)) return -1;
          } else {
            decoder->iso_output_flag = false;
            if (jsrt_dec_error(decoder, out) < 0) goto iso_fail;
          }
          break;
        case JSRT_ISO_KATAKANA:
          if (byte == 0x1B) next_state = JSRT_ISO_ESC_START;
          else if (byte == -1) goto iso_done;
          else if (byte >= 0x21 && byte <= 0x5F) {
            decoder->iso_output_flag = false;
            if (!jsrt_dbuf_put_cp(out, 0xFF61 + byte - 0x21)) return -1;
          } else {
            decoder->iso_output_flag = false;
            if (jsrt_dec_error(decoder, out) < 0) goto iso_fail;
          }
          break;
        case JSRT_ISO_LEAD:
          if (byte == 0x1B) next_state = JSRT_ISO_ESC_START;
          else if (byte == -1) goto iso_done;
          else if (byte >= 0x21 && byte <= 0x7E) {
            decoder->iso_output_flag = false;
            decoder->iso_lead = (uint8_t)byte;
            next_state = JSRT_ISO_TRAIL;
          } else {
            decoder->iso_output_flag = false;
            if (jsrt_dec_error(decoder, out) < 0) goto iso_fail;
          }
          break;
        case JSRT_ISO_TRAIL:
          if (byte == 0x1B) {
            next_state = JSRT_ISO_ESC_START;
            if (jsrt_dec_error(decoder, out) < 0) goto iso_fail;
          } else if (byte >= 0x21 && byte <= 0x7E) {
            int cp = jsrt_multibyte_cp(2, (size_t)((decoder->iso_lead - 0x21) * 94 + byte - 0x21));
            next_state = JSRT_ISO_LEAD;
            if (cp < 0) {
              if (jsrt_dec_error(decoder, out) < 0) goto iso_fail;
            } else if (!jsrt_dbuf_put_cp(out, cp)) return -1;
          } else if (byte == -1) {
            next_state = JSRT_ISO_LEAD;
            if (jsrt_dec_error(decoder, out) < 0) goto iso_fail;
          } else {
            next_state = JSRT_ISO_LEAD;
            if (jsrt_dec_error(decoder, out) < 0) goto iso_fail;
          }
          break;
        case JSRT_ISO_ESC_START:
          if (byte == 0x24 || byte == 0x28) {
            decoder->iso_lead = (uint8_t)byte;
            next_state = JSRT_ISO_ESC;
          } else if (byte == -1) {
            decoder->iso_state = decoder->iso_output_state;
            decoder->iso_output_flag = false;
            if (jsrt_dec_error(decoder, out) < 0) goto iso_fail;
            i--;
            continue;
          } else {
            decoder->iso_state = decoder->iso_output_state;
            decoder->iso_output_flag = false;
            if (jsrt_dec_error(decoder, out) < 0) goto iso_fail;
            i--;
            continue;
          }
          break;
        case JSRT_ISO_ESC: {
          int state = -1;
          if (decoder->iso_lead == 0x28 && byte == 0x42) state = JSRT_ISO_ASCII;
          else if (decoder->iso_lead == 0x28 && byte == 0x4A) state = JSRT_ISO_ROMAN;
          else if (decoder->iso_lead == 0x28 && byte == 0x49) state = JSRT_ISO_KATAKANA;
          else if (decoder->iso_lead == 0x24 && (byte == 0x40 || byte == 0x42)) state = JSRT_ISO_LEAD;
          if (state >= 0) {
            bool prev = decoder->iso_output_flag;
            next_state = state;
            decoder->iso_output_state = state;
            decoder->iso_output_flag = true;
            if (prev && jsrt_dec_error(decoder, out) < 0) goto iso_fail;
          } else {
            uint8_t lead = decoder->iso_lead;
            decoder->iso_state = decoder->iso_output_state;
            decoder->iso_output_flag = false;
            if (jsrt_dec_error(decoder, out) < 0) goto iso_fail;
            /* Rewind both bytes from the failed escape sequence. */
            i = (i >= 2) ? i - 2 : 0;
            if (i == 0 && byte == -1) { (void)lead; goto iso_done; }
            continue;
          }
          break;
        }
        default: return -1;
      }
      decoder->iso_state = next_state;
      if (at_eof) break;
    }
iso_done:
    if (!stream) jsrt_iso_reset(decoder);
    return 0;
iso_fail:
    if (!stream) jsrt_iso_reset(decoder);
    return -1;
  }

  size_t i = 0;
  while (i < len) {
    size_t start = i;
    uint8_t first = bytes[i++];
    if (first < 0x80) {
      if (!jsrt_dbuf_put_cp(out, first)) return -1;
      continue;
    }
    if (userdef) {
      if (!jsrt_dbuf_put_cp(out, 0xF780 + first - 0x80)) return -1;
      continue;
    }

    int cp = -1;
    bool prepend = false;
    bool incomplete = false;
    int table = -1;

    if (gb18030) {
      if (first == 0x80) cp = 0x20AC;
      else if (first < 0x81 || first > 0xFE) cp = -1;
      else if (i == len) incomplete = true;
      else {
        uint8_t second = bytes[i++];
        if (second >= 0x40 && second <= 0xFE && second != 0x7F) {
          size_t pointer = (size_t)(first - 0x81) * 190 +
                           (second - (second < 0x7F ? 0x40 : 0x41));
          cp = jsrt_multibyte_cp(0, pointer);
        } else if (second >= 0x30 && second <= 0x39) {
          if (i == len) incomplete = true;
          else {
            uint8_t third = bytes[i++];
            if (third < 0x81 || third > 0xFE) { prepend = true; }
            else if (i == len) incomplete = true;
            else {
              uint8_t fourth = bytes[i++];
              if (fourth < 0x30 || fourth > 0x39) prepend = true;
              else {
                uint32_t pointer = (uint32_t)(first - 0x81) * 12600 +
                                   (uint32_t)(second - 0x30) * 1260 +
                                   (uint32_t)(third - 0x81) * 10 +
                                   (uint32_t)(fourth - 0x30);
                cp = jsrt_gb18030_range_cp(pointer);
              }
            }
          }
          if (prepend) { i = start + 1; }
        } else {
          prepend = (second < 0x80);
          if (prepend) i = start + 1;
        }
      }
    } else if (big5) {
      if (first < 0x81 || first > 0xFE) cp = -1;
      else if (i == len) incomplete = true;
      else {
        uint8_t second = bytes[i++];
        bool valid = (second >= 0x40 && second <= 0x7E) || (second >= 0xA1 && second <= 0xFE);
        if (!valid) {
          prepend = (second < 0x80);
          if (prepend) i = start + 1;
        } else {
          size_t pointer = (size_t)(first - 0x81) * 157 +
                           (second - (second < 0x7F ? 0x40 : 0x62));
          static const int combos[4][2] = {{1133, 0x00CA}, {1135, 0x00CA},
                                           {1164, 0x00EA}, {1166, 0x00EA}};
          static const int marks[4] = {0x0304, 0x030C, 0x0304, 0x030C};
          int combo = -1;
          for (int k = 0; k < 4; k++) if ((int)pointer == combos[k][0]) combo = k;
          if (combo >= 0) {
            if (!jsrt_dbuf_put_cp(out, combos[combo][1]) || !jsrt_dbuf_put_cp(out, marks[combo])) return -1;
            continue;
          }
          cp = jsrt_multibyte_cp(1, pointer);
          if (cp < 0) { prepend = (second < 0x80); if (prepend) i = start + 1; }
        }
      }
    } else if (sjis) {
      if (first == 0x80) cp = 0x0080;
      else if (first >= 0xA1 && first <= 0xDF) cp = 0xFF61 + first - 0xA1;
      else if ((first >= 0x81 && first <= 0x9F) || (first >= 0xE0 && first <= 0xFC)) {
        if (i == len) incomplete = true;
        else {
          uint8_t second = bytes[i++];
          bool valid = second >= 0x40 && second <= 0xFC && second != 0x7F;
          if (!valid) { prepend = (second < 0x80); if (prepend) i = start + 1; }
          else {
            size_t pointer = (size_t)(first - (first < 0xA0 ? 0x81 : 0xC1)) * 188 +
                             (second - (second < 0x7F ? 0x40 : 0x41));
            if (pointer >= 8836 && pointer <= 10715) cp = 0xE000 + (int)pointer - 8836;
            else cp = jsrt_multibyte_cp(2, pointer);
            if (cp < 0) { prepend = (second < 0x80); if (prepend) i = start + 1; }
          }
        }
      }
    } else if (euckr) {
      if (first < 0x81 || first > 0xFE) cp = -1;
      else if (i == len) incomplete = true;
      else {
        uint8_t second = bytes[i++];
        if (second < 0x41 || second > 0xFE) { prepend = (second < 0x80); if (prepend) i = start + 1; }
        else {
          cp = jsrt_multibyte_cp(4, (size_t)(first - 0x81) * 190 + (second - 0x41));
          if (cp < 0) { prepend = (second < 0x80); if (prepend) i = start + 1; }
        }
      }
    } else if (eucjp) {
      size_t seq_len = 0;
      if (first == 0x8E || (first >= 0xA1 && first <= 0xFE)) seq_len = 2;
      else if (first == 0x8F) seq_len = 3;
      else cp = -1;
      if (seq_len) {
        if (len - start < seq_len) incomplete = true;
        else {
          uint8_t second = bytes[start + 1];
          uint8_t third = seq_len == 3 ? bytes[start + 2] : 0;
          bool valid_second = first == 0x8E ? (second >= 0xA1 && second <= 0xDF)
                                            : (second >= 0xA1 && second <= 0xFE);
          bool valid_third = seq_len != 3 || (third >= 0xA1 && third <= 0xFE);
          if (!valid_second || !valid_third) {
            prepend = true;
            i = (second < 0x80) ? start + 1 : start + seq_len;
          } else {
            i = start + seq_len;
            if (first == 0x8E) cp = 0xFF61 + second - 0xA1;
            else {
              uint8_t pl = (first == 0x8F) ? second : first;
              uint8_t pt = (first == 0x8F) ? third : second;
              table = (first == 0x8F) ? 3 : 2;
              cp = jsrt_multibyte_cp(table, (size_t)(pl - 0xA1) * 94 + (pt - 0xA1));
              if (cp < 0) prepend = true;
            }
          }
        }
      }
    }

    if (incomplete && stream) {
      /* Retain the exact partial sequence for the next decode() call. */
      size_t rem = len - start;
      uint8_t* hold = (uint8_t*)realloc(decoder->incomplete, decoder->incomplete_len + rem);
      if (!hold) return -1;
      decoder->incomplete = hold;
      memcpy(hold + decoder->incomplete_len, bytes + start, rem);
      decoder->incomplete_len += rem;
      break;
    }
    if (incomplete) cp = -1;  /* final call: no prepend, emit one error */

    if (cp < 0) {
      if (jsrt_dec_error(decoder, out) < 0) return -1;
    } else if (!jsrt_dbuf_put_cp(out, cp)) return -1;
  }
  return 0;
}

static bool jsrt_is_multibyte_encoding(const char* enc) {
  return strcmp(enc, "GBK") == 0 || strcmp(enc, "gb18030") == 0 ||
         strcmp(enc, "Big5") == 0 || strcmp(enc, "Shift_JIS") == 0 ||
         strcmp(enc, "EUC-KR") == 0 || strcmp(enc, "EUC-JP") == 0 ||
         strcmp(enc, "ISO-2022-JP") == 0 || strcmp(enc, "x-user-defined") == 0;
}

static JSValue JSRT_DecodeMultibyteChunk(JSContext* ctx, JSRT_TextDecoder* decoder,
                                         const uint8_t* input, size_t input_len, bool stream) {
  const uint8_t* combined = input;
  size_t combined_len = input_len;
  uint8_t* combined_buf = NULL;
  if (decoder->incomplete && decoder->incomplete_len > 0) {
    combined_len = decoder->incomplete_len + input_len;
    combined_buf = (uint8_t*)malloc(combined_len ? combined_len : 1);
    if (!combined_buf) return JS_ThrowOutOfMemory(ctx);
    memcpy(combined_buf, decoder->incomplete, decoder->incomplete_len);
    if (input_len) memcpy(combined_buf + decoder->incomplete_len, input, input_len);
    combined = combined_buf;
    free(decoder->incomplete);
    decoder->incomplete = NULL;
    decoder->incomplete_len = 0;
  }

  size_t start = 0;
  if (!decoder->ignore_bom && !(stream && decoder->bom_checked)) {
    decoder->bom_checked = true;
    if (combined_len >= 3 && combined[0] == 0xEF && combined[1] == 0xBB && combined[2] == 0xBF) {
      start = 3;
    }
  }

  DynBuf output;
  dbuf_init2(&output, JS_GetRuntime(ctx), (DynBufReallocFunc*)js_realloc_rt);
  int rc = jsrt_decode_multibyte_chunk(ctx, decoder, combined + start, combined_len - start,
                                       stream, &output);
  free(combined_buf);
  if (rc < 0) {
    dbuf_free(&output);
    if (decoder->fatal) {
      JSValue err = JS_NewTypeError(ctx, "The encoded data was not valid for encoding %s",
                                    decoder->encoding);
      JS_SetPropertyStr(ctx, err, "code", JS_NewString(ctx, "ERR_ENCODING_INVALID_ENCODED_DATA"));
      return JS_Throw(ctx, err);
    }
    free(decoder->incomplete);
    decoder->incomplete = NULL;
    decoder->incomplete_len = 0;
    if (!stream) decoder->bom_checked = false;
    return JS_ThrowOutOfMemory(ctx);
  }
  JSValue result = JS_NewStringLen(ctx, (const char*)output.buf, output.size);
  dbuf_free(&output);
  if (!stream) {
    free(decoder->incomplete);
    decoder->incomplete = NULL;
    decoder->incomplete_len = 0;
    decoder->bom_checked = false;
  }
  return result;
}

// Decode a chunk of UTF-8 bytes into a JS string with full handling of the
// `fatal`, `ignoreBOM` and `stream` options.
//
// - fatal: invalid UTF-8 sequences throw a TypeError instead of being replaced
//   by U+FFFD.
// - ignoreBOM: when false (the default) a leading UTF-8 BOM (EF BB BF) is
//   skipped. In stream mode the BOM is only consumed once, on the first call.
// - stream: when true, an incomplete trailing multi-byte sequence is retained
//   on the decoder and prepended to the next call's input. When false, any
//   previously retained bytes are flushed and the decoder state is reset.
//
// `input`/`input_len` is the current chunk (must remain valid for the duration
// of the call). The caller is responsible for freeing any backing store after
// this returns (including on the exception path).
static JSValue JSRT_DecodeUTF8Chunk(JSContext* ctx, JSRT_TextDecoder* decoder,
                                    const uint8_t* input, size_t input_len, bool stream) {
  // Combine any retained incomplete bytes with the new input.
  const uint8_t* combined;
  size_t combined_len;
  uint8_t* combined_buf = NULL;  // non-NULL when we allocated a merge buffer
  if (decoder->incomplete && decoder->incomplete_len > 0) {
    combined_len = decoder->incomplete_len + input_len;
    combined_buf = malloc(combined_len ? combined_len : 1);
    if (!combined_buf) {
      return JS_ThrowOutOfMemory(ctx);
    }
    memcpy(combined_buf, decoder->incomplete, decoder->incomplete_len);
    if (input_len) {
      memcpy(combined_buf + decoder->incomplete_len, input, input_len);
    }
    combined = combined_buf;
    // Drop the previously retained bytes; they are now part of `combined`.
    free(decoder->incomplete);
    decoder->incomplete = NULL;
    decoder->incomplete_len = 0;
  } else {
    combined = input;
    combined_len = input_len;
  }

  // BOM sniffing. In non-stream mode every call is a fresh decode so the BOM is
  // always considered. In stream mode it is only consumed on the first call.
  size_t start = 0;
  if (!decoder->ignore_bom && !(stream && decoder->bom_checked)) {
    decoder->bom_checked = true;
    if (combined_len >= 3 && combined[0] == 0xEF && combined[1] == 0xBB && combined[2] == 0xBF) {
      start = 3;
    }
  }

  DynBuf output;
  dbuf_init2(&output, JS_GetRuntime(ctx), (DynBufReallocFunc*)js_realloc_rt);

  const uint8_t* p = combined + start;
  const uint8_t* end = combined + combined_len;

  while (p < end) {
    // ASCII fast path: copy runs of 1-byte code points in one dbuf_put instead
    // of one call per character. TextDecoder is a hot path for HTTP/streaming
    // bodies which are overwhelmingly ASCII.
    if (*p < 0x80) {
      const uint8_t* run = p + 1;
      while (run < end && *run < 0x80)
        run++;
      if (dbuf_put(&output, p, run - p)) {
        dbuf_free(&output);
        free(combined_buf);
        return JS_ThrowOutOfMemory(ctx);
      }
      p = run;
      continue;
    }

    const uint8_t* next;
    int c = validate_utf8_sequence(p, end - p, &next);
    if (c >= 0) {
      // Valid sequence: copy the raw UTF-8 bytes through unchanged.
      if (dbuf_put(&output, p, next - p)) {
        dbuf_free(&output);
        free(combined_buf);
        return JS_ThrowOutOfMemory(ctx);
      }
      p = next;
      continue;
    }

    // Before treating this as an error, check whether the remaining bytes could
    // be the start of an incomplete multi-byte sequence whose continuation
    // bytes have not arrived yet (only relevant in stream mode).
    if (stream) {
      uint8_t lead = p[0];
      size_t remaining = end - p;
      size_t expected = 0;
      if ((lead & 0xE0) == 0xC0) {
        expected = 2;
      } else if ((lead & 0xF0) == 0xE0) {
        expected = 3;
      } else if ((lead & 0xF8) == 0xF0) {
        expected = 4;
      }
      if (expected > 0 && remaining < expected) {
        bool valid_prefix = true;
        for (size_t i = 1; i < remaining; i++) {
          if ((p[i] & 0xC0) != 0x80) {
            valid_prefix = false;
            break;
          }
        }
        if (valid_prefix) {
          // Retain the incomplete prefix for the next decode() call.
          decoder->incomplete = malloc(remaining);
          if (!decoder->incomplete) {
            dbuf_free(&output);
            free(combined_buf);
            return JS_ThrowOutOfMemory(ctx);
          }
          memcpy(decoder->incomplete, p, remaining);
          decoder->incomplete_len = remaining;
          p = end;  // consumed the rest as retained
          break;
        }
      }
    }

    // Genuinely invalid byte.
    if (decoder->fatal) {
      dbuf_free(&output);
      free(combined_buf);
      // Node sets code=ERR_ENCODING_INVALID_ENCODED_DATA on this TypeError.
      JSValue err = JS_NewTypeError(ctx, "The encoded data was not valid for encoding utf-8");
      JS_SetPropertyStr(ctx, err, "code", JS_NewString(ctx, "ERR_ENCODING_INVALID_ENCODED_DATA"));
      return JS_Throw(ctx, err);
    }
    // Non-fatal: replace the bad byte with U+FFFD and advance by one byte.
    static const uint8_t kReplacement[3] = {0xEF, 0xBF, 0xBD};
    if (dbuf_put(&output, kReplacement, 3)) {
      dbuf_free(&output);
      free(combined_buf);
      return JS_ThrowOutOfMemory(ctx);
    }
    p = p + 1;
  }

  JSValue result = JS_NewStringLen(ctx, (const char*)output.buf, output.size);
  dbuf_free(&output);
  free(combined_buf);

  // In non-stream mode, drop any retained state so the next call starts fresh.
  if (!stream) {
    free(decoder->incomplete);
    decoder->incomplete = NULL;
    decoder->incomplete_len = 0;
    decoder->bom_checked = false;
  }

  return result;
}

static JSValue JSRT_TextDecoderDecode(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_TextDecoder* decoder = JS_GetOpaque2(ctx, this_val, JSRT_TextDecoderClassID);
  if (!decoder) {
    return JS_EXCEPTION;
  }

  if (argc == 0 || JS_IsUndefined(argv[0])) {
    return JS_NewString(ctx, "");
  }

  // Read the `stream` option (default false). When true, incomplete trailing
  // multi-byte sequences are retained on the decoder for the next call.
  bool stream = false;
  if (argc > 1 && JS_IsObject(argv[1])) {
    JSValue stream_val = JS_GetPropertyStr(ctx, argv[1], "stream");
    if (!JS_IsUndefined(stream_val)) {
      stream = JS_ToBool(ctx, stream_val);
    }
    JS_FreeValue(ctx, stream_val);
  }

  // Unified binary input extraction: ArrayBuffer / SharedArrayBuffer /
  // TypedArray / DataView. jsrt_typed_array_data() applies side-effect-free
  // class guards, so no wrong-type TypeError lingers in ctx (the same class
  // of bug as the catvod regression), and byteOffset is already folded into
  // start. The returned pointer is GC-managed and must NOT be freed.
  jsrt_str_t input_view;
  if (JS_IsException(jsrt_typed_array_data(ctx, argv[0], &input_view))) {
    return JS_ThrowTypeError(ctx, "input must be an ArrayBuffer, typed array, or DataView");
  }
  const uint8_t* input_data = input_view.start;
  size_t input_len = input_view.length;

  if (input_len == 0 && (decoder->incomplete == NULL || decoder->incomplete_len == 0)) {
    return JS_NewString(ctx, "");
  }

  // Skip BOM if not ignoring it and present
  size_t start_pos = 0;
  if (!decoder->ignore_bom && input_len >= 3 && input_data[0] == 0xEF && input_data[1] == 0xBB &&
      input_data[2] == 0xBF) {
    start_pos = 3;
  }

  // Validate input if fatal mode is enabled. UTF-8 validation is performed by
  // JSRT_DecodeUTF8Chunk so that streaming / incomplete sequences are handled.
  if (decoder->fatal) {
    if (strcmp(decoder->encoding, "utf-16le") == 0) {
      size_t remaining_len = input_len - start_pos;
      if (remaining_len % 2 != 0) {
        return JS_ThrowTypeError(ctx, "Incomplete UTF-16LE code unit");
      }
    } else if (strcmp(decoder->encoding, "utf-16be") == 0) {
      size_t remaining_len = input_len - start_pos;
      if (remaining_len % 2 != 0) {
        return JS_ThrowTypeError(ctx, "Incomplete UTF-16BE code unit");
      }
    }
  }

  // Handle different encodings
  JSValue result;
  if (strcmp(decoder->encoding, "replacement") == 0) {
    /*
     * The WHATWG "replacement" encoding maps every byte to U+FFFD.
     *
     * Without this branch it fell through to the UTF-8 decoder, so
     * new TextDecoder('replacement').decode(new Uint8Array([65])) returned
     * "A" instead of "\uFFFD".
     */
    if (decoder->fatal) {
      return JS_ThrowTypeError(ctx, "The encoded data was not valid for encoding replacement");
    }
    size_t remaining_len = input_len - start_pos;
    char* utf8_output = (char*)malloc(remaining_len * 3 + 1);
    if (!utf8_output) {
      return JS_ThrowOutOfMemory(ctx);
    }
    size_t utf8_len = 0;
    for (size_t i = 0; i < remaining_len; i++) {
      utf8_output[utf8_len++] = (char)0xEF;
      utf8_output[utf8_len++] = (char)0xBF;
      utf8_output[utf8_len++] = (char)0xBD;
    }
    utf8_output[utf8_len] = '\0';
    result = JS_NewStringLen(ctx, utf8_output, utf8_len);
    free(utf8_output);
  } else if (jsrt_is_multibyte_encoding(decoder->encoding)) {
    /* Multi-byte WHATWG decoders manage their own BOM, streaming and fatal
     * semantics (their lead bytes can be ASCII range in error-recovery). */
    result = JSRT_DecodeMultibyteChunk(ctx, decoder, input_data, input_len, stream);
  } else if (strcmp(decoder->encoding, "utf-16le") == 0 || strcmp(decoder->encoding, "UTF-16LE") == 0) {
    // UTF-16LE decoding
    size_t remaining_len = input_len - start_pos;
    const uint8_t* utf16_data = input_data + start_pos;

    // Calculate maximum UTF-8 output size (worst case: all non-ASCII characters = 3 bytes each)
    size_t utf8_capacity = remaining_len * 3 + 1;
    char* utf8_output = malloc(utf8_capacity);
    if (!utf8_output) {
      return JS_EXCEPTION;
    }

    size_t utf8_len = 0;
    size_t i = 0;

    while (i + 1 < remaining_len) {
      // Read UTF-16LE code unit (little-endian)
      uint16_t code_unit = utf16_data[i] | (utf16_data[i + 1] << 8);
      i += 2;

      if (code_unit < 0x80) {
        // ASCII
        utf8_output[utf8_len++] = (char)code_unit;
      } else if (code_unit < 0x800) {
        // 2-byte UTF-8
        utf8_output[utf8_len++] = 0xC0 | (code_unit >> 6);
        utf8_output[utf8_len++] = 0x80 | (code_unit & 0x3F);
      } else if (code_unit >= 0xD800 && code_unit <= 0xDBFF) {
        // High surrogate - check for low surrogate
        if (i + 1 < remaining_len) {
          uint16_t low_surrogate = utf16_data[i] | (utf16_data[i + 1] << 8);
          if (low_surrogate >= 0xDC00 && low_surrogate <= 0xDFFF) {
            // Valid surrogate pair - decode to code point
            uint32_t code_point = 0x10000 + ((code_unit & 0x3FF) << 10) + (low_surrogate & 0x3FF);
            i += 2;

            // Encode as 4-byte UTF-8
            utf8_output[utf8_len++] = 0xF0 | (code_point >> 18);
            utf8_output[utf8_len++] = 0x80 | ((code_point >> 12) & 0x3F);
            utf8_output[utf8_len++] = 0x80 | ((code_point >> 6) & 0x3F);
            utf8_output[utf8_len++] = 0x80 | (code_point & 0x3F);
          } else {
            // Lone high surrogate - replace with U+FFFD
            utf8_output[utf8_len++] = 0xEF;
            utf8_output[utf8_len++] = 0xBF;
            utf8_output[utf8_len++] = 0xBD;
          }
        } else {
          // Lone high surrogate at end - replace with U+FFFD
          utf8_output[utf8_len++] = 0xEF;
          utf8_output[utf8_len++] = 0xBF;
          utf8_output[utf8_len++] = 0xBD;
        }
      } else if (code_unit >= 0xDC00 && code_unit <= 0xDFFF) {
        // Lone low surrogate - replace with U+FFFD
        utf8_output[utf8_len++] = 0xEF;
        utf8_output[utf8_len++] = 0xBF;
        utf8_output[utf8_len++] = 0xBD;
      } else {
        // 3-byte UTF-8
        utf8_output[utf8_len++] = 0xE0 | (code_unit >> 12);
        utf8_output[utf8_len++] = 0x80 | ((code_unit >> 6) & 0x3F);
        utf8_output[utf8_len++] = 0x80 | (code_unit & 0x3F);
      }
    }

    utf8_output[utf8_len] = '\0';
    result = JS_NewStringLen(ctx, utf8_output, utf8_len);
    free(utf8_output);
  } else if (strcmp(decoder->encoding, "utf-16be") == 0 || strcmp(decoder->encoding, "UTF-16BE") == 0) {
    // UTF-16BE decoding
    size_t remaining_len = input_len - start_pos;
    const uint8_t* utf16_data = input_data + start_pos;

    size_t utf8_capacity = remaining_len * 3 + 1;
    char* utf8_output = malloc(utf8_capacity);
    if (!utf8_output) {
      return JS_EXCEPTION;
    }

    size_t utf8_len = 0;
    size_t i = 0;

    while (i + 1 < remaining_len) {
      // Read UTF-16BE code unit (big-endian)
      uint16_t code_unit = (utf16_data[i] << 8) | utf16_data[i + 1];
      i += 2;

      if (code_unit < 0x80) {
        // ASCII
        utf8_output[utf8_len++] = (char)code_unit;
      } else if (code_unit < 0x800) {
        // 2-byte UTF-8
        utf8_output[utf8_len++] = 0xC0 | (code_unit >> 6);
        utf8_output[utf8_len++] = 0x80 | (code_unit & 0x3F);
      } else if (code_unit >= 0xD800 && code_unit <= 0xDBFF) {
        // High surrogate - check for low surrogate
        if (i + 1 < remaining_len) {
          uint16_t low_surrogate = (utf16_data[i] << 8) | utf16_data[i + 1];
          if (low_surrogate >= 0xDC00 && low_surrogate <= 0xDFFF) {
            // Valid surrogate pair - decode to code point
            uint32_t code_point = 0x10000 + ((code_unit & 0x3FF) << 10) + (low_surrogate & 0x3FF);
            i += 2;

            // Encode as 4-byte UTF-8
            utf8_output[utf8_len++] = 0xF0 | (code_point >> 18);
            utf8_output[utf8_len++] = 0x80 | ((code_point >> 12) & 0x3F);
            utf8_output[utf8_len++] = 0x80 | ((code_point >> 6) & 0x3F);
            utf8_output[utf8_len++] = 0x80 | (code_point & 0x3F);
          } else {
            // Lone high surrogate - replace with U+FFFD
            utf8_output[utf8_len++] = 0xEF;
            utf8_output[utf8_len++] = 0xBF;
            utf8_output[utf8_len++] = 0xBD;
          }
        } else {
          // Lone high surrogate at end - replace with U+FFFD
          utf8_output[utf8_len++] = 0xEF;
          utf8_output[utf8_len++] = 0xBF;
          utf8_output[utf8_len++] = 0xBD;
        }
      } else if (code_unit >= 0xDC00 && code_unit <= 0xDFFF) {
        // Lone low surrogate - replace with U+FFFD
        utf8_output[utf8_len++] = 0xEF;
        utf8_output[utf8_len++] = 0xBF;
        utf8_output[utf8_len++] = 0xBD;
      } else {
        // 3-byte UTF-8
        utf8_output[utf8_len++] = 0xE0 | (code_unit >> 12);
        utf8_output[utf8_len++] = 0x80 | ((code_unit >> 6) & 0x3F);
        utf8_output[utf8_len++] = 0x80 | (code_unit & 0x3F);
      }
    }

    utf8_output[utf8_len] = '\0';
    result = JS_NewStringLen(ctx, utf8_output, utf8_len);
    free(utf8_output);
  } else {
    // UTF-8 (and other encodings handled as UTF-8). Defer to the streaming
    // decoder which honours fatal / ignoreBOM / stream.
    result = JSRT_DecodeUTF8Chunk(ctx, decoder, input_data, input_len, stream);
  }

  return result;
}

// Setup functions
void JSRT_RuntimeSetupStdEncoding(JSRT_Runtime* rt) {
  JSContext* ctx = rt->ctx;

  // Register TextEncoder class
  JS_NewClassID(&JSRT_TextEncoderClassID);
  JS_NewClass(rt->rt, JSRT_TextEncoderClassID, &JSRT_TextEncoderClass);

  JSValue text_encoder_proto = JS_NewObject(ctx);
  JS_SetPropertyStr(ctx, text_encoder_proto, "encode", JS_NewCFunction(ctx, JSRT_TextEncoderEncode, "encode", 1));
  JS_SetPropertyStr(ctx, text_encoder_proto, "encodeInto",
                    JS_NewCFunction(ctx, JSRT_TextEncoderEncodeInto, "encodeInto", 2));
  JS_SetClassProto(ctx, JSRT_TextEncoderClassID, text_encoder_proto);

  JSValue text_encoder_ctor =
      JS_NewCFunction2(ctx, JSRT_TextEncoderConstructor, "TextEncoder", 0, JS_CFUNC_constructor, 0);
  /* Node/WHATWG: constructor.prototype must point at the class proto, otherwise
   * `x instanceof TextEncoder` throws and `TextEncoder.prototype.encode` is undefined. */
  JS_SetConstructor(ctx, text_encoder_ctor, text_encoder_proto);
  JS_SetPropertyStr(ctx, rt->global, "TextEncoder", text_encoder_ctor);

  // Register TextDecoder class
  JS_NewClassID(&JSRT_TextDecoderClassID);
  JS_NewClass(rt->rt, JSRT_TextDecoderClassID, &JSRT_TextDecoderClass);

  JSValue text_decoder_proto = JS_NewObject(ctx);
  JS_SetPropertyStr(ctx, text_decoder_proto, "decode", JS_NewCFunction(ctx, JSRT_TextDecoderDecode, "decode", 1));
  JS_SetClassProto(ctx, JSRT_TextDecoderClassID, text_decoder_proto);

  JSValue text_decoder_ctor =
      JS_NewCFunction2(ctx, JSRT_TextDecoderConstructor, "TextDecoder", 2, JS_CFUNC_constructor, 0);
  JS_SetConstructor(ctx, text_decoder_ctor, text_decoder_proto);
  JS_SetPropertyStr(ctx, rt->global, "TextDecoder", text_decoder_ctor);

  JSRT_Debug("Encoding API setup completed");
}

// Public UTF-8 validation function for use by other modules
int JSRT_ValidateUTF8Sequence(const uint8_t* data, size_t len, const uint8_t** next) {
  return validate_utf8_sequence(data, len, next);
}