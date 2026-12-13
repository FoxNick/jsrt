#include "dom.h"
#include "browser_loader_js.h"

#include <quickjs.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../util/debug.h"

/* forward declarations */
void JSRT_SetupDomBindings(JSRT_Runtime* rt);
static JSValue jsrt_dom_document_write(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
static JSValue jsrt_dom_set_id(JSContext* ctx, JSValueConst this_val, JSValueConst val);
static JSValue jsrt_dom_set_className(JSContext* ctx, JSValueConst this_val, JSValueConst val);
void JSRT_DomRegisterExtraMethods(JSContext* ctx, JSValue proto);
void JSRT_DomRegisterExtraGlobals(JSContext* ctx, JSRT_Runtime* rt);
static JSValue jsrt_dom_createComment(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);

// DOMException name-to-code mapping according to Web IDL spec
typedef struct {
  const char* name;
  uint16_t code;
} DOMExceptionInfo;

static const DOMExceptionInfo dom_exception_names[] = {
    {"IndexSizeError", 1},
    {"DOMStringSizeError", 2},  // Deprecated but kept for compatibility
    {"HierarchyRequestError", 3},
    {"WrongDocumentError", 4},
    {"InvalidCharacterError", 5},
    {"NoDataAllowedError", 6},  // Deprecated
    {"NoModificationAllowedError", 7},
    {"NotFoundError", 8},
    {"NotSupportedError", 9},
    {"InUseAttributeError", 10},
    {"InvalidStateError", 11},
    {"SyntaxError", 12},
    {"InvalidModificationError", 13},
    {"NamespaceError", 14},
    {"InvalidAccessError", 15},
    {"ValidationError", 16},  // Deprecated
    {"TypeMismatchError", 17},
    {"SecurityError", 18},
    {"NetworkError", 19},
    {"AbortError", 20},
    {"URLMismatchError", 21},
    {"QuotaExceededError", 22},
    {"TimeoutError", 23},
    {"InvalidNodeTypeError", 24},
    {"DataCloneError", 25},
    // Modern exceptions without legacy codes
    {"EncodingError", 0},
    {"NotReadableError", 0},
    {"UnknownError", 0},
    {"ConstraintError", 0},
    {"DataError", 0},
    {"TransactionInactiveError", 0},
    {"ReadOnlyError", 0},
    {"VersionError", 0},
    {"OperationError", 0},
    {"NotAllowedError", 0},
    {NULL, 0}};

static uint16_t get_exception_code(const char* name) {
  for (int i = 0; dom_exception_names[i].name != NULL; i++) {
    if (strcmp(dom_exception_names[i].name, name) == 0) {
      return dom_exception_names[i].code;
    }
  }
  return 0;  // Default for unknown exceptions
}

static JSClassID JSRT_DOMExceptionClassID;

typedef struct {
  char* name;
  char* message;
  uint16_t code;
} JSRT_DOMException;

static void JSRT_DOMExceptionFinalize(JSRuntime* rt, JSValue val) {
  JSRT_DOMException* exception = JS_GetOpaque(val, JSRT_DOMExceptionClassID);
  if (exception) {
    free(exception->name);
    free(exception->message);
    free(exception);
  }
}

static JSClassDef JSRT_DOMExceptionClass = {
    .class_name = "DOMException",
    .finalizer = JSRT_DOMExceptionFinalize,
};

static JSValue JSRT_DOMExceptionConstructor(JSContext* ctx, JSValueConst new_target, int argc, JSValueConst* argv) {
  const char* message = "";
  const char* name = "Error";

  // Get message (optional first argument)
  if (argc >= 1 && !JS_IsUndefined(argv[0])) {
    message = JS_ToCString(ctx, argv[0]);
    if (!message) {
      return JS_EXCEPTION;
    }
  }

  // Get name (optional second argument)
  if (argc >= 2 && !JS_IsUndefined(argv[1])) {
    const char* name_arg = JS_ToCString(ctx, argv[1]);
    if (!name_arg) {
      if (argc >= 1)
        JS_FreeCString(ctx, message);
      return JS_EXCEPTION;
    }
    name = name_arg;
  }

  JSRT_DOMException* exception = malloc(sizeof(JSRT_DOMException));
  exception->message = strdup(message ? message : "");
  exception->name = strdup(name ? name : "Error");
  exception->code = get_exception_code(exception->name);

  JSValue obj = JS_NewObjectClass(ctx, JSRT_DOMExceptionClassID);
  if (JS_IsException(obj)) {
    free(exception->name);
    free(exception->message);
    free(exception);
    if (argc >= 1)
      JS_FreeCString(ctx, message);
    if (argc >= 2)
      JS_FreeCString(ctx, name);
    return JS_EXCEPTION;
  }
  JS_SetOpaque(obj, exception);

  // Respect new.target.prototype so subclassing (e.g. `class X extends
  // DOMException`) works. For plain `new DOMException(...)` this is equivalent
  // to the class prototype already set by JS_NewObjectClass.
  if (JS_IsObject(new_target)) {
    JSValue proto = JS_GetPropertyStr(ctx, new_target, "prototype");
    if (JS_IsObject(proto)) {
      JS_SetPrototype(ctx, obj, proto);
    }
    JS_FreeValue(ctx, proto);
  }

  // DOMException inherits from Error; mirror Error instances by attaching a
  // `stack` own property. Use the engine-native JS_NewError (which builds the
  // backtrace internally) as the template instead of calling the global Error
  // constructor: fewer API calls and immune to monkey-patching of global Error.
  {
    JSValue tmp_error = JS_NewError(ctx);
    if (!JS_IsException(tmp_error)) {
      JSValue stack = JS_GetPropertyStr(ctx, tmp_error, "stack");
      if (JS_IsString(stack)) {
        // JS_DefinePropertyValueStr takes ownership of `stack`.
        JS_DefinePropertyValueStr(ctx, obj, "stack", stack, JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE);
      } else {
        JS_FreeValue(ctx, stack);
      }
      JS_FreeValue(ctx, tmp_error);
    }
  }

  if (argc >= 1)
    JS_FreeCString(ctx, message);
  if (argc >= 2)
    JS_FreeCString(ctx, name);

  return obj;
}

static JSValue JSRT_DOMExceptionGetName(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_DOMException* exception = JS_GetOpaque2(ctx, this_val, JSRT_DOMExceptionClassID);
  if (!exception)
    return JS_EXCEPTION;
  return JS_NewString(ctx, exception->name);
}

static JSValue JSRT_DOMExceptionGetMessage(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_DOMException* exception = JS_GetOpaque2(ctx, this_val, JSRT_DOMExceptionClassID);
  if (!exception)
    return JS_EXCEPTION;
  return JS_NewString(ctx, exception->message);
}

static JSValue JSRT_DOMExceptionGetCode(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_DOMException* exception = JS_GetOpaque2(ctx, this_val, JSRT_DOMExceptionClassID);
  if (!exception)
    return JS_EXCEPTION;
  return JS_NewUint32(ctx, exception->code);
}

void JSRT_RuntimeSetupStdDOM(JSRT_Runtime* rt) {
  JSContext* ctx = rt->ctx;

  JSRT_Debug("JSRT_RuntimeSetupStdDOM: initializing DOMException");

  // Register DOMException class
  JS_NewClassID(&JSRT_DOMExceptionClassID);
  JS_NewClass(rt->rt, JSRT_DOMExceptionClassID, &JSRT_DOMExceptionClass);

  JSValue dom_exception_proto = JS_NewObject(ctx);

  // Add property getters
  JSValue get_name = JS_NewCFunction(ctx, JSRT_DOMExceptionGetName, "get name", 0);
  JSValue get_message = JS_NewCFunction(ctx, JSRT_DOMExceptionGetMessage, "get message", 0);
  JSValue get_code = JS_NewCFunction(ctx, JSRT_DOMExceptionGetCode, "get code", 0);

  JSAtom name_atom = JS_NewAtom(ctx, "name");
  JSAtom message_atom = JS_NewAtom(ctx, "message");
  JSAtom code_atom = JS_NewAtom(ctx, "code");

  JS_DefinePropertyGetSet(ctx, dom_exception_proto, name_atom, get_name, JS_UNDEFINED, JS_PROP_CONFIGURABLE);
  JS_DefinePropertyGetSet(ctx, dom_exception_proto, message_atom, get_message, JS_UNDEFINED, JS_PROP_CONFIGURABLE);
  JS_DefinePropertyGetSet(ctx, dom_exception_proto, code_atom, get_code, JS_UNDEFINED, JS_PROP_CONFIGURABLE);

  JS_FreeAtom(ctx, name_atom);
  JS_FreeAtom(ctx, message_atom);
  JS_FreeAtom(ctx, code_atom);

  JS_SetClassProto(ctx, JSRT_DOMExceptionClassID, dom_exception_proto);

  // DOMException inherits from Error per WebIDL: make
  // DOMException.prototype.__proto__ === Error.prototype so that
  // `new DOMException(...) instanceof Error` is true.
  {
    JSValue global_obj = JS_GetGlobalObject(ctx);
    JSValue error_ctor = JS_GetPropertyStr(ctx, global_obj, "Error");
    JSValue error_proto = JS_GetPropertyStr(ctx, error_ctor, "prototype");
    JS_FreeValue(ctx, error_ctor);
    JS_FreeValue(ctx, global_obj);
    if (JS_IsObject(error_proto)) {
      JS_SetPrototype(ctx, dom_exception_proto, error_proto);
    }
    JS_FreeValue(ctx, error_proto);
  }

  // DOMException.prototype[Symbol.toStringTag] = "DOMException"
  {
    JSValue global_obj = JS_GetGlobalObject(ctx);
    JSValue symbol_obj = JS_GetPropertyStr(ctx, global_obj, "Symbol");
    JSValue to_string_tag = JS_GetPropertyStr(ctx, symbol_obj, "toStringTag");
    JS_FreeValue(ctx, symbol_obj);
    JS_FreeValue(ctx, global_obj);
    JSAtom to_string_tag_atom = JS_ValueToAtom(ctx, to_string_tag);
    JS_DefinePropertyValue(ctx, dom_exception_proto, to_string_tag_atom, JS_NewString(ctx, "DOMException"),
                           JS_PROP_CONFIGURABLE);
    JS_FreeAtom(ctx, to_string_tag_atom);
    JS_FreeValue(ctx, to_string_tag);
  }

  JSValue dom_exception_ctor =
      JS_NewCFunction2(ctx, JSRT_DOMExceptionConstructor, "DOMException", 2, JS_CFUNC_constructor, 0);

  // Add legacy static constants to the DOMException constructor
  // These are required for WPT compliance and backwards compatibility
  JS_SetPropertyStr(ctx, dom_exception_ctor, "INDEX_SIZE_ERR", JS_NewInt32(ctx, 1));
  JS_SetPropertyStr(ctx, dom_exception_ctor, "DOMSTRING_SIZE_ERR", JS_NewInt32(ctx, 2));
  JS_SetPropertyStr(ctx, dom_exception_ctor, "HIERARCHY_REQUEST_ERR", JS_NewInt32(ctx, 3));
  JS_SetPropertyStr(ctx, dom_exception_ctor, "WRONG_DOCUMENT_ERR", JS_NewInt32(ctx, 4));
  JS_SetPropertyStr(ctx, dom_exception_ctor, "INVALID_CHARACTER_ERR", JS_NewInt32(ctx, 5));
  JS_SetPropertyStr(ctx, dom_exception_ctor, "NO_DATA_ALLOWED_ERR", JS_NewInt32(ctx, 6));
  JS_SetPropertyStr(ctx, dom_exception_ctor, "NO_MODIFICATION_ALLOWED_ERR", JS_NewInt32(ctx, 7));
  JS_SetPropertyStr(ctx, dom_exception_ctor, "NOT_FOUND_ERR", JS_NewInt32(ctx, 8));
  JS_SetPropertyStr(ctx, dom_exception_ctor, "NOT_SUPPORTED_ERR", JS_NewInt32(ctx, 9));
  JS_SetPropertyStr(ctx, dom_exception_ctor, "INUSE_ATTRIBUTE_ERR", JS_NewInt32(ctx, 10));
  JS_SetPropertyStr(ctx, dom_exception_ctor, "INVALID_STATE_ERR", JS_NewInt32(ctx, 11));
  JS_SetPropertyStr(ctx, dom_exception_ctor, "SYNTAX_ERR", JS_NewInt32(ctx, 12));
  JS_SetPropertyStr(ctx, dom_exception_ctor, "INVALID_MODIFICATION_ERR", JS_NewInt32(ctx, 13));
  JS_SetPropertyStr(ctx, dom_exception_ctor, "NAMESPACE_ERR", JS_NewInt32(ctx, 14));
  JS_SetPropertyStr(ctx, dom_exception_ctor, "INVALID_ACCESS_ERR", JS_NewInt32(ctx, 15));
  JS_SetPropertyStr(ctx, dom_exception_ctor, "VALIDATION_ERR", JS_NewInt32(ctx, 16));
  JS_SetPropertyStr(ctx, dom_exception_ctor, "TYPE_MISMATCH_ERR", JS_NewInt32(ctx, 17));
  JS_SetPropertyStr(ctx, dom_exception_ctor, "SECURITY_ERR", JS_NewInt32(ctx, 18));
  JS_SetPropertyStr(ctx, dom_exception_ctor, "NETWORK_ERR", JS_NewInt32(ctx, 19));
  JS_SetPropertyStr(ctx, dom_exception_ctor, "ABORT_ERR", JS_NewInt32(ctx, 20));
  JS_SetPropertyStr(ctx, dom_exception_ctor, "URL_MISMATCH_ERR", JS_NewInt32(ctx, 21));
  JS_SetPropertyStr(ctx, dom_exception_ctor, "QUOTA_EXCEEDED_ERR", JS_NewInt32(ctx, 22));
  JS_SetPropertyStr(ctx, dom_exception_ctor, "TIMEOUT_ERR", JS_NewInt32(ctx, 23));
  JS_SetPropertyStr(ctx, dom_exception_ctor, "INVALID_NODE_TYPE_ERR", JS_NewInt32(ctx, 24));
  JS_SetPropertyStr(ctx, dom_exception_ctor, "DATA_CLONE_ERR", JS_NewInt32(ctx, 25));

  // Set the constructor's prototype property (non-enumerable for WPT compliance)
  JS_DefinePropertyValueStr(ctx, dom_exception_ctor, "prototype", JS_DupValue(ctx, dom_exception_proto),
                            JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE);

  // Ensure DOMException.prototype.constructor === DOMException. Without this it
  // would be inherited from Error.prototype as `Error` now that the prototype
  // chain includes Error.prototype.
  JS_DefinePropertyValueStr(ctx, dom_exception_proto, "constructor", JS_DupValue(ctx, dom_exception_ctor),
                            JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE);

  JS_SetPropertyStr(ctx, rt->global, "DOMException", dom_exception_ctor);

  JSRT_Debug("DOMException setup completed");

  /* Register lightweight DOM bindings (Node/Element/Document, document/window). */
  JSRT_SetupDomBindings(rt);
}

/* ============================================================================
 * Lightweight DOM tree + HTML parser (jsrt-native, no glib).
 * Added on top of the existing DOMException support above.
 * ==========================================================================*/

#include <ctype.h>

#if defined(_WIN32)
#define JSRT_STRCASECMP _stricmp
#define JSRT_STRNCASECMP _strnicmp
#else
#define JSRT_STRCASECMP strcasecmp
#define JSRT_STRNCASECMP strncasecmp
#endif

static char* jsrt_dom_strdup(const char* s) {
  if (!s) return NULL;
  size_t n = strlen(s) + 1;
  char* p = (char*)malloc(n);
  if (p) memcpy(p, s, n);
  return p;
}

static void jsrt_dom_strlower(char* s) {
  if (!s) return;
  for (; *s; s++) *s = (char)tolower((unsigned char)*s);
}

JSRTDomState* JSRT_DomGetState(JSRT_Runtime* rt) {
  if (!rt) return NULL;
  return (JSRTDomState*)rt->dom_state;
}

/* Free per-runtime DOM state (called from JSRT_RuntimeFree before JS runtime teardown). */
void JSRT_DomFreeState(JSRT_Runtime* rt) {
  if (!rt || !rt->dom_state) return;
  JSRTDomState* st = (JSRTDomState*)rt->dom_state;
  if (rt->ctx && !JS_IsUndefined(st->document_obj)) JS_FreeValue(rt->ctx, st->document_obj);
  free(st->cookie);
  /* free orphaned (detached) nodes first */
  JSRTDomOrphan* o = st->orphans;
  while (o) {
    JSRTDomOrphan* next = o->next;
    if (rt->rt) JSRT_DomFree(rt->rt, o->node);
    free(o);
    o = next;
  }
  if (rt->rt && st->document) JSRT_DomFree(rt->rt, st->document);
  free(st);
  rt->dom_state = NULL;
}

/* Detach a subtree but keep it alive in the orphan list: a JS wrapper may still
 * reference the node, so freeing it now would create a dangling opaque pointer. */
static void jsrt_dom_orphan(JSRT_Runtime* rt, JSRTDomNode* node) {
  if (!rt || !node) return;
  if (!rt->dom_state) rt->dom_state = calloc(1, sizeof(JSRTDomState));
  JSRTDomState* st = (JSRTDomState*)rt->dom_state;
  JSRTDomOrphan* o = (JSRTDomOrphan*)malloc(sizeof(JSRTDomOrphan));
  if (!o) return;
  o->node = node; o->next = st->orphans; st->orphans = o;
}

JSRTDomNode* JSRT_DomNew(JSRuntime* jsrt, JSRTDomNodeKind kind, const char* name, const char* text) {
  (void)jsrt;
  JSRTDomNode* n = (JSRTDomNode*)calloc(1, sizeof(JSRTDomNode));
  if (!n) return NULL;
  n->kind = kind;
  n->name = jsrt_dom_strdup(name ? name : "");
  n->text = jsrt_dom_strdup(text ? text : "");
  n->wrapper = JS_UNDEFINED;
  n->script_executed = false;
  return n;
}

void JSRT_DomFree(JSRuntime* jsrt, JSRTDomNode* node) {
  if (!node) return;
  JSRTDomNode* c = node->first_child;
  while (c) {
    JSRTDomNode* next = c->next;
    JSRT_DomFree(jsrt, c);
    c = next;
  }
  JSRTDomAttr* a = node->attrs;
  while (a) {
    JSRTDomAttr* next = a->next;
    free(a->name); free(a->value); free(a);
    a = next;
  }
  if (!JS_IsUndefined(node->wrapper)) {
    JS_FreeValueRT(jsrt, node->wrapper);
    node->wrapper = JS_UNDEFINED;
  }
  free(node->name); free(node->text); free(node);
}

void JSRT_DomAppend(JSRuntime* jsrt, JSRTDomNode* parent, JSRTDomNode* child) {
  (void)jsrt;
  if (!parent || !child) return;
  if (child->parent) JSRT_DomRemove(jsrt, child);
  child->parent = parent;
  child->prev = parent->last_child;
  child->next = NULL;
  if (parent->last_child) parent->last_child->next = child;
  else parent->first_child = child;
  parent->last_child = child;
}

void JSRT_DomInsertBefore(JSRuntime* jsrt, JSRTDomNode* parent, JSRTDomNode* child, JSRTDomNode* ref) {
  (void)jsrt;
  if (!parent || !child) return;
  if (child->parent) JSRT_DomRemove(jsrt, child);
  child->parent = parent;
  if (!ref) { JSRT_DomAppend(jsrt, parent, child); return; }
  child->prev = ref->prev; child->next = ref;
  if (ref->prev) ref->prev->next = child; else parent->first_child = child;
  ref->prev = child;
}

void JSRT_DomRemove(JSRuntime* jsrt, JSRTDomNode* child) {
  (void)jsrt;
  if (!child || !child->parent) return;
  JSRTDomNode* p = child->parent;
  if (child->prev) child->prev->next = child->next; else p->first_child = child->next;
  if (child->next) child->next->prev = child->prev; else p->last_child = child->prev;
  child->parent = NULL; child->prev = child->next = NULL;
}

void JSRT_DomSetAttr(JSRuntime* jsrt, JSRTDomNode* el, const char* name, const char* value) {
  (void)jsrt;
  if (!el || !name) return;
  for (JSRTDomAttr* a = el->attrs; a; a = a->next) {
    if (!JSRT_STRCASECMP(a->name, name)) {
      free(a->value); a->value = jsrt_dom_strdup(value ? value : ""); return;
    }
  }
  JSRTDomAttr* a = (JSRTDomAttr*)calloc(1, sizeof(JSRTDomAttr));
  if (!a) return;
  a->name = jsrt_dom_strdup(name); jsrt_dom_strlower(a->name);
  a->value = jsrt_dom_strdup(value ? value : "");
  a->next = el->attrs; el->attrs = a;
}

const char* JSRT_DomGetAttr(const JSRTDomNode* el, const char* name) {
  if (!el || !name) return NULL;
  for (JSRTDomAttr* a = el->attrs; a; a = a->next) {
    if (!JSRT_STRCASECMP(a->name, name)) return a->value;
  }
  return NULL;
}

void JSRT_DomRemoveAttr(JSRuntime* jsrt, JSRTDomNode* el, const char* name) {
  (void)jsrt;
  if (!el || !name) return;
  JSRTDomAttr* prev = NULL, *a = el->attrs;
  while (a) {
    if (!JSRT_STRCASECMP(a->name, name)) {
      if (prev) prev->next = a->next; else el->attrs = a->next;
      free(a->name); free(a->value); free(a); return;
    }
    prev = a; a = a->next;
  }
}

bool JSRT_DomIsTag(const JSRTDomNode* n, const char* tag) {
  return n && n->kind == JSRT_DOM_NODE_ELEMENT && tag && !JSRT_STRCASECMP(n->name, tag);
}

void JSRT_DomSetText(JSRuntime* jsrt, JSRTDomNode* n, const char* text) {
  (void)jsrt;
  if (!n) return;
  free(n->text); n->text = jsrt_dom_strdup(text ? text : "");
}

static JSRTDomNode* dom_get_by_id(const JSRTDomNode* root, const char* id) {
  if (!root || !id) return NULL;
  if (root->kind == JSRT_DOM_NODE_ELEMENT) {
    const char* v = JSRT_DomGetAttr(root, "id");
    if (v && !strcmp(v, id)) return (JSRTDomNode*)root;
  }
  for (JSRTDomNode* c = root->first_child; c; c = c->next) {
    JSRTDomNode* r = dom_get_by_id(c, id);
    if (r) return r;
  }
  return NULL;
}

JSRTDomNode* JSRT_DomGetElementById(const JSRTDomNode* root, const char* id) {
  return dom_get_by_id(root, id);
}

/* Match a simple selector: tag, #id, .class, tag#id, tag.class, [attr], comma lists. */
static bool dom_match_simple(const JSRTDomNode* n, const char* sel) {
  if (!n || n->kind != JSRT_DOM_NODE_ELEMENT || !sel || !*sel) return false;
  const char* p = sel;
  size_t taglen = 0;
  while (p[taglen] && p[taglen] != '#' && p[taglen] != '.' && p[taglen] != '[') taglen++;
  if (taglen) {
    if (strlen(n->name) != taglen || JSRT_STRNCASECMP(n->name, p, taglen)) return false;
  }
  p += taglen;
  while (*p) {
    if (*p == '#') {
      p++; size_t l = 0; while (p[l] && p[l] != '#' && p[l] != '.' && p[l] != '[') l++;
      const char* id = JSRT_DomGetAttr(n, "id");
      if (!id || strlen(id) != l || strncmp(id, p, l)) return false;
      p += l;
    } else if (*p == '.') {
      p++; size_t l = 0; while (p[l] && p[l] != '#' && p[l] != '.' && p[l] != '[') l++;
      const char* cls = JSRT_DomGetAttr(n, "class");
      bool found = false;
      if (cls) {
        const char* s = cls;
        while (*s) {
          while (*s == ' ') s++;
          size_t tl = 0; while (s[tl] && s[tl] != ' ') tl++;
          if (tl == l && !strncmp(s, p, l)) { found = true; break; }
          s += tl;
        }
      }
      if (!found) return false;
      p += l;
    } else if (*p == '[') {
      p++; size_t l = 0; while (p[l] && p[l] != ']') l++;
      char* nm = (char*)malloc(l + 1); memcpy(nm, p, l); nm[l] = 0;
      bool ok = JSRT_DomGetAttr(n, nm) != NULL;
      free(nm);
      if (!ok) return false;
      p += l; if (*p == ']') p++;
    } else return false;
  }
  return true;
}

static bool dom_match_selector(const JSRTDomNode* n, const char* selector) {
  const char* s = selector;
  while (*s) {
    const char* comma = strchr(s, ',');
    size_t len = comma ? (size_t)(comma - s) : strlen(s);
    char* one = (char*)malloc(len + 1);
    memcpy(one, s, len); one[len] = 0;
    while (*one == ' ') memmove(one, one + 1, strlen(one));
    size_t ol = strlen(one); while (ol && one[ol-1] == ' ') one[--ol] = 0;
    bool m = dom_match_simple(n, one);
    free(one);
    if (m) return true;
    if (!comma) break;
    s = comma + 1;
  }
  return false;
}

static JSRTDomNode* dom_query_first(const JSRTDomNode* root, const char* sel) {
  if (!root) return NULL;
  if (dom_match_selector(root, sel)) return (JSRTDomNode*)root;
  for (JSRTDomNode* c = root->first_child; c; c = c->next) {
    JSRTDomNode* r = dom_query_first(c, sel);
    if (r) return r;
  }
  return NULL;
}

JSRTDomNode* JSRT_DomQuerySelector(const JSRTDomNode* root, const char* selector) {
  if (!root || !selector) return NULL;
  return dom_query_first(root, selector);
}

static void dom_query_all(const JSRTDomNode* root, const char* sel, JSRTDomNode*** arr, size_t* n, size_t* cap) {
  if (!root) return;
  if (dom_match_selector(root, sel)) {
    if (*n >= *cap) { *cap = *cap ? *cap * 2 : 8; *arr = (JSRTDomNode**)realloc(*arr, *cap * sizeof(JSRTDomNode*)); }
    (*arr)[(*n)++] = (JSRTDomNode*)root;
  }
  for (JSRTDomNode* c = root->first_child; c; c = c->next) dom_query_all(c, sel, arr, n, cap);
}

size_t JSRT_DomQuerySelectorAll(const JSRTDomNode* root, const char* selector, JSRTDomNode*** out) {
  size_t n = 0, cap = 0; JSRTDomNode** arr = NULL;
  dom_query_all(root, selector, &arr, &n, &cap);
  *out = arr; return n;
}

/* Serialization helpers */
static void dom_append_escaped(char** buf, size_t* len, size_t* cap, const char* s, bool attr) {
  if (!s) return;
  for (const char* q = s; *q; q++) {
    const char* rep = NULL;
    if (*q == '<') rep = "&lt;"; else if (*q == '>') rep = "&gt;";
    else if (*q == '&') rep = "&amp;"; else if (attr && *q == '"') rep = "&quot;";
    size_t add = rep ? strlen(rep) : 1;
    if (*len + add + 1 > *cap) { *cap = (*cap ? *cap * 2 : 64) + add; *buf = (char*)realloc(*buf, *cap); }
    if (rep) { memcpy(*buf + *len, rep, add); *len += add; }
    else (*buf)[(*len)++] = *q;
  }
}

static void dom_serialize(const JSRTDomNode* n, char** buf, size_t* len, size_t* cap, bool self) {
  if (!n) return;
  if (self) {
    switch (n->kind) {
      case JSRT_DOM_NODE_TEXT: dom_append_escaped(buf, len, cap, n->text, false); return;
      case JSRT_DOM_NODE_COMMENT: {
        if (*len + 8 > *cap) { *cap = (*len + 8) * 2; *buf = (char*)realloc(*buf, *cap); }
        memcpy(*buf + *len, "<!--", 4); *len += 4;
        dom_append_escaped(buf, len, cap, n->text, false);
        if (*len + 3 > *cap) { *cap = (*len + 3) * 2; *buf = (char*)realloc(*buf, *cap); }
        memcpy(*buf + *len, "-->", 3); *len += 3; return;
      }
      case JSRT_DOM_NODE_DOCTYPE: {
        if (*len + 16 > *cap) { *cap = (*len + 16) * 2; *buf = (char*)realloc(*buf, *cap); }
        memcpy(*buf + *len, "<!DOCTYPE ", 10); *len += 10;
        dom_append_escaped(buf, len, cap, n->name, false);
        (*buf)[(*len)++] = '>'; return;
      }
      case JSRT_DOM_NODE_ELEMENT: {
        size_t nl = strlen(n->name);
        if (*len + nl + 3 > *cap) { *cap = (*len + nl + 3) * 2; *buf = (char*)realloc(*buf, *cap); }
        (*buf)[(*len)++] = '<'; memcpy(*buf + *len, n->name, nl); *len += nl;
        for (JSRTDomAttr* a = n->attrs; a; a = a->next) {
          (*buf)[(*len)++] = ' ';
          dom_append_escaped(buf, len, cap, a->name, false);
          if (*len + 3 > *cap) { *cap = (*len + 3) * 2; *buf = (char*)realloc(*buf, *cap); }
          memcpy(*buf + *len, "=\"", 2); *len += 2;
          dom_append_escaped(buf, len, cap, a->value, true);
          (*buf)[(*len)++] = '"';
        }
        (*buf)[(*len)++] = '>';
        for (JSRTDomNode* c = n->first_child; c; c = c->next) dom_serialize(c, buf, len, cap, true);
        if (*len + nl + 4 > *cap) { *cap = (*len + nl + 4) * 2; *buf = (char*)realloc(*buf, *cap); }
        memcpy(*buf + *len, "</", 2); *len += 2;
        memcpy(*buf + *len, n->name, nl); *len += nl;
        (*buf)[(*len)++] = '>'; return;
      }
      default: break;
    }
  }
  for (JSRTDomNode* c = n->first_child; c; c = c->next) dom_serialize(c, buf, len, cap, true);
}

char* JSRT_DomInnerHTML(const JSRTDomNode* n) {
  char* buf = NULL; size_t len = 0, cap = 0;
  dom_serialize(n, &buf, &len, &cap, false);
  if (!buf) buf = (char*)malloc(1);
  buf[len] = 0; return buf;
}

char* JSRT_DomOuterHTML(const JSRTDomNode* n) {
  char* buf = NULL; size_t len = 0, cap = 0;
  dom_serialize(n, &buf, &len, &cap, true);
  if (!buf) buf = (char*)malloc(1);
  buf[len] = 0; return buf;
}

static void dom_collect_text(const JSRTDomNode* n, char** buf, size_t* len, size_t* cap) {
  if (!n) return;
  if (n->kind == JSRT_DOM_NODE_TEXT) {
    size_t add = strlen(n->text);
    if (*len + add + 1 > *cap) { *cap = (*len + add + 1) * 2; *buf = (char*)realloc(*buf, *cap); }
    memcpy(*buf + *len, n->text, add); *len += add;
  }
  for (JSRTDomNode* c = n->first_child; c; c = c->next) dom_collect_text(c, buf, len, cap);
}

char* JSRT_DomTextContent(const JSRTDomNode* n) {
  char* buf = NULL; size_t len = 0, cap = 0;
  dom_collect_text(n, &buf, &len, &cap);
  if (!buf) buf = (char*)malloc(1);
  buf[len] = 0; return buf;
}

/* ---- HTML parser ---- */
static const char* kDomVoidTags[] = {
  "area","base","br","col","embed","hr","img","input","link","meta","param",
  "source","track","wbr", NULL
};
static const char* kDomRawTags[] = {
  "script","style","textarea","title","xmp","iframe","noembed","noframes", NULL
};
static bool dom_in_list(const char* tag, const char* const* list) {
  if (!tag) return false;
  for (int i = 0; list[i]; i++) if (!JSRT_STRCASECMP(tag, list[i])) return true;
  return false;
}

typedef struct {
  JSRuntime* jsrt;
  const char* s;
  size_t len;
  size_t pos;
  JSRTDomNode* doc;
  JSRTDomNode* root;
  JSRTDomNode* head;
  JSRTDomNode* body;
  bool raw;
  char raw_tag[32];
} DomHtmlParser;

static char* dom_dupn(const char* s, size_t n) {
  char* p = (char*)malloc(n + 1);
  if (p) { memcpy(p, s, n); p[n] = 0; }
  return p;
}

static void dom_emit_text(DomHtmlParser* p, const char* s, size_t n, JSRTDomNode* parent) {
  if (n == 0) return;
  JSRTDomNode* last = parent->last_child;
  if (last && last->kind == JSRT_DOM_NODE_TEXT) {
    size_t old = strlen(last->text ? last->text : "");
    char* merged = (char*)realloc(last->text, old + n + 1);
    if (merged) { memcpy(merged + old, s, n); merged[old+n] = 0; last->text = merged; }
    return;
  }
  char* t = dom_dupn(s, n);
  JSRTDomNode* node = JSRT_DomNew(p->jsrt, JSRT_DOM_NODE_TEXT, NULL, t);
  free(t);
  if (node) JSRT_DomAppend(p->jsrt, parent, node);
}

static void dom_parse_attrs(DomHtmlParser* p, JSRTDomNode* el, char endch) {
  (void)endch;
  while (p->pos < p->len) {
    while (p->pos < p->len && isspace((unsigned char)p->s[p->pos])) p->pos++;
    if (p->pos >= p->len) return;
    char c = p->s[p->pos];
    if (c == '>') { p->pos++; return; }
    if (c == '/') { p->pos++; continue; }
    size_t ns = p->pos;
    while (p->pos < p->len) {
      char x = p->s[p->pos];
      if (isspace((unsigned char)x) || x == '=' || x == '>' || x == '/') break;
      p->pos++;
    }
    if (p->pos == ns) { p->pos++; continue; }
    char* name = dom_dupn(p->s + ns, p->pos - ns);
    while (p->pos < p->len && isspace((unsigned char)p->s[p->pos])) p->pos++;
    if (p->pos < p->len && p->s[p->pos] == '=') {
      p->pos++;
      while (p->pos < p->len && isspace((unsigned char)p->s[p->pos])) p->pos++;
      char* value = NULL;
      if (p->pos < p->len && (p->s[p->pos] == '"' || p->s[p->pos] == '\'')) {
        char q = p->s[p->pos++]; size_t vs = p->pos;
        while (p->pos < p->len && p->s[p->pos] != q) p->pos++;
        value = dom_dupn(p->s + vs, p->pos - vs);
        if (p->pos < p->len) p->pos++;
      } else {
        size_t vs = p->pos;
        while (p->pos < p->len && !isspace((unsigned char)p->s[p->pos]) && p->s[p->pos] != '>') p->pos++;
        value = dom_dupn(p->s + vs, p->pos - vs);
      }
      JSRT_DomSetAttr(p->jsrt, el, name, value ? value : "");
      free(value);
    } else {
      JSRT_DomSetAttr(p->jsrt, el, name, "");
    }
    free(name);
  }
}

static JSRTDomNode* dom_pop_to_tag(DomHtmlParser* p, const char* tag) {
  JSRTDomNode* cur = p->root;
  while (cur && cur->kind == JSRT_DOM_NODE_ELEMENT && JSRT_STRCASECMP(cur->name, tag)) cur = cur->parent;
  if (!cur || cur->kind != JSRT_DOM_NODE_ELEMENT) return NULL;
  p->root = cur->parent;
  return cur;
}

static void dom_handle_end_tag(DomHtmlParser* p) {
  p->pos += 2;
  size_t ns = p->pos;
  while (p->pos < p->len && p->s[p->pos] != '>') p->pos++;
  char* tag = dom_dupn(p->s + ns, p->pos - ns);
  if (p->pos < p->len) p->pos++;
  jsrt_dom_strlower(tag);
  dom_pop_to_tag(p, tag);
  if (!JSRT_STRCASECMP(tag, "script") || !JSRT_STRCASECMP(tag, "style") ||
      !JSRT_STRCASECMP(tag, "textarea") || !JSRT_STRCASECMP(tag, "title")) {
    p->raw = false; p->raw_tag[0] = 0;
  }
  free(tag);
}

static void dom_handle_start_tag(DomHtmlParser* p) {
  p->pos++;
  size_t ns = p->pos;
  while (p->pos < p->len) {
    char c = p->s[p->pos];
    if (isspace((unsigned char)c) || c == '>' || c == '/') break;
    p->pos++;
  }
  if (p->pos == ns) { p->pos++; return; }
  char* tag = dom_dupn(p->s + ns, p->pos - ns);
  jsrt_dom_strlower(tag);
  JSRTDomNode* parent = p->root;
  if (!JSRT_STRCASECMP(tag, "head") && p->head) parent = p->head;
  else if (!JSRT_STRCASECMP(tag, "body") && p->body) parent = p->body;
  JSRTDomNode* el = JSRT_DomNew(p->jsrt, JSRT_DOM_NODE_ELEMENT, tag, NULL);
  free(tag);
  if (!el) return;
  dom_parse_attrs(p, el, '>');
  JSRT_DomAppend(p->jsrt, parent, el);
  if (JSRT_DomIsTag(el, "head") && !p->head) p->head = el;
  if (JSRT_DomIsTag(el, "body") && !p->body) p->body = el;
  if (dom_in_list(el->name, kDomVoidTags)) return;
  if (dom_in_list(el->name, kDomRawTags)) {
    snprintf(p->raw_tag, sizeof(p->raw_tag), "%s", el->name);
    p->raw = true; p->root = el;
  } else {
    p->root = el;
  }
}

static void dom_consume_raw(DomHtmlParser* p) {
  size_t start = p->pos;
  size_t close = (size_t)-1;
  size_t tl = strlen(p->raw_tag);
  while (p->pos < p->len) {
    if (p->s[p->pos] == '<' && p->pos + 2 + tl <= p->len && p->s[p->pos+1] == '/' &&
        !JSRT_STRNCASECMP(p->s + p->pos + 2, p->raw_tag, tl)) { close = p->pos; break; }
    p->pos++;
  }
  size_t end = (close == (size_t)-1) ? p->len : close;
  dom_emit_text(p, p->s + start, end - start, p->root);
  if (close != (size_t)-1) dom_handle_end_tag(p);
}

JSRTDomNode* JSRT_HtmlParse(JSRuntime* jsrt, const char* input, size_t len) {
  DomHtmlParser p;
  memset(&p, 0, sizeof(p));
  p.jsrt = jsrt; p.s = input; p.len = len; p.pos = 0;
  p.doc = JSRT_DomNew(jsrt, JSRT_DOM_NODE_DOCUMENT, "#document", NULL);
  if (!p.doc) return NULL;
  p.root = p.doc;
  while (p.pos < p.len) {
    if (p.raw) { dom_consume_raw(&p); continue; }
    if (p.s[p.pos] == '<') {
      if (p.pos + 4 <= p.len && !memcmp(p.s + p.pos, "<!--", 4)) {
        size_t start = p.pos + 4; p.pos += 4;
        while (p.pos + 3 <= p.len && memcmp(p.s + p.pos, "-->", 3)) p.pos++;
        char* c = dom_dupn(p.s + start, p.pos - start);
        JSRTDomNode* cn = JSRT_DomNew(jsrt, JSRT_DOM_NODE_COMMENT, NULL, c);
        free(c);
        if (cn) JSRT_DomAppend(jsrt, p.root, cn);
        if (p.pos + 3 <= p.len) p.pos += 3;
        continue;
      }
      if (p.pos + 9 <= p.len && !JSRT_STRNCASECMP(p.s + p.pos, "<!DOCTYPE", 9)) {
        size_t start = p.pos + 9; p.pos += 9;
        while (p.pos < p.len && p.s[p.pos] != '>') p.pos++;
        while (start < p.len && isspace((unsigned char)p.s[start])) start++;
        char* name = dom_dupn(p.s + start, p.pos - start);
        JSRTDomNode* dt = JSRT_DomNew(jsrt, JSRT_DOM_NODE_DOCTYPE, name, NULL);
        free(name);
        if (dt) JSRT_DomAppend(jsrt, p.doc, dt);
        if (p.pos < p.len) p.pos++;
        continue;
      }
      if (p.pos + 1 < p.len && p.s[p.pos+1] == '/') { dom_handle_end_tag(&p); continue; }
      if (p.pos + 1 < p.len && (isalpha((unsigned char)p.s[p.pos+1]) || p.s[p.pos+1] == '!')) {
        dom_handle_start_tag(&p); continue;
      }
      dom_emit_text(&p, p.s + p.pos, 1, p.root); p.pos++; continue;
    }
    size_t start = p.pos;
    while (p.pos < p.len && p.s[p.pos] != '<') p.pos++;
    dom_emit_text(&p, p.s + start, p.pos - start, p.root);
  }
  return p.doc;
}
/* ---- JS bindings: Node / Element / Document + document/window globals ---- */

static JSClassID JSRT_DomNodeClassID;   /* all DOM node kinds share one class; kind from opaque */

static void JSRT_DomNodeFinalizer(JSRuntime* rt, JSValue val) {
  JSRTDomNode* node = (JSRTDomNode*)JS_GetOpaque(val, JSRT_DomNodeClassID);
  /* wrapper owns a ref; node owns a ref. Finalizer just clears the back-pointer.
   * Node tree lifetime is owned by JSRT_DomState (freed with the runtime). */
  (void)rt;
  if (node && !JS_IsUndefined(node->wrapper) &&
      JS_VALUE_GET_TAG(node->wrapper) == JS_VALUE_GET_TAG(val) &&
      JS_VALUE_GET_PTR(node->wrapper) == JS_VALUE_GET_PTR(val))
    node->wrapper = JS_UNDEFINED;
}

static JSClassDef JSRT_DomNodeClass = {
    .class_name = "Node",
    .finalizer = JSRT_DomNodeFinalizer,
};

/* Get or create the cached JS wrapper for a DOM node. */
static JSValue jsrt_dom_wrap(JSContext* ctx, JSRTDomNode* node) {
  if (!node) return JS_NULL;
  if (!JS_IsUndefined(node->wrapper)) return JS_DupValue(ctx, node->wrapper);
  JSValue obj = JS_NewObjectClass(ctx, JSRT_DomNodeClassID);
  if (JS_IsException(obj)) return obj;
  JS_SetOpaque(obj, node);
  node->wrapper = JS_DupValue(ctx, obj);
  return obj;
}

static JSRTDomNode* jsrt_dom_unwrap(JSContext* ctx, JSValueConst v) {
  return (JSRTDomNode*)JS_GetOpaque2(ctx, v, JSRT_DomNodeClassID);
}

/* ---- Node/Element getters ---- */
static JSValue jsrt_dom_get_nodeType(JSContext* ctx, JSValueConst this_val) {
  JSRTDomNode* n = jsrt_dom_unwrap(ctx, this_val);
  if (!n) return JS_NewInt32(ctx, 0);
  int t = 0;
  switch (n->kind) {
    case JSRT_DOM_NODE_DOCUMENT: t = 9; break;
    case JSRT_DOM_NODE_DOCTYPE: t = 10; break;
    case JSRT_DOM_NODE_ELEMENT: t = 1; break;
    case JSRT_DOM_NODE_TEXT: t = 3; break;
    case JSRT_DOM_NODE_COMMENT: t = 8; break;
  }
  return JS_NewInt32(ctx, t);
}

static JSValue jsrt_dom_get_nodeName(JSContext* ctx, JSValueConst this_val) {
  JSRTDomNode* n = jsrt_dom_unwrap(ctx, this_val);
  if (!n) return JS_NewString(ctx, "");
  if (n->kind == JSRT_DOM_NODE_ELEMENT) {
    char upper[256]; size_t i = 0;
    for (const char* p = n->name; *p && i < sizeof(upper)-1; p++) upper[i++] = (char)toupper((unsigned char)*p);
    upper[i] = 0;
    return JS_NewString(ctx, upper);
  }
  if (n->kind == JSRT_DOM_NODE_DOCUMENT) return JS_NewString(ctx, "#document");
  if (n->kind == JSRT_DOM_NODE_TEXT) return JS_NewString(ctx, "#text");
  if (n->kind == JSRT_DOM_NODE_COMMENT) return JS_NewString(ctx, "#comment");
  return JS_NewString(ctx, n->name ? n->name : "");
}

static JSValue jsrt_dom_get_nodeValue(JSContext* ctx, JSValueConst this_val) {
  JSRTDomNode* n = jsrt_dom_unwrap(ctx, this_val);
  if (!n) return JS_NULL;
  if (n->kind == JSRT_DOM_NODE_TEXT || n->kind == JSRT_DOM_NODE_COMMENT)
    return JS_NewString(ctx, n->text ? n->text : "");
  return JS_NULL;
}

static JSValue jsrt_dom_get_tagName(JSContext* ctx, JSValueConst this_val) {
  JSRTDomNode* n = jsrt_dom_unwrap(ctx, this_val);
  if (!n || n->kind != JSRT_DOM_NODE_ELEMENT) return JS_UNDEFINED;
  char upper[256]; size_t i = 0;
  for (const char* p = n->name; *p && i < sizeof(upper)-1; p++) upper[i++] = (char)toupper((unsigned char)*p);
  upper[i] = 0;
  return JS_NewString(ctx, upper);
}

static JSValue jsrt_dom_get_id(JSContext* ctx, JSValueConst this_val) {
  JSRTDomNode* n = jsrt_dom_unwrap(ctx, this_val);
  if (!n) return JS_NewString(ctx, "");
  const char* v = JSRT_DomGetAttr(n, "id");
  return JS_NewString(ctx, v ? v : "");
}

static JSValue jsrt_dom_get_className(JSContext* ctx, JSValueConst this_val) {
  JSRTDomNode* n = jsrt_dom_unwrap(ctx, this_val);
  if (!n) return JS_NewString(ctx, "");
  const char* v = JSRT_DomGetAttr(n, "class");
  return JS_NewString(ctx, v ? v : "");
}

static JSValue jsrt_dom_get_innerHTML(JSContext* ctx, JSValueConst this_val) {
  JSRTDomNode* n = jsrt_dom_unwrap(ctx, this_val);
  if (!n) return JS_NewString(ctx, "");
  char* html = JSRT_DomInnerHTML(n);
  JSValue r = JS_NewString(ctx, html ? html : "");
  free(html);
  return r;
}

static JSValue jsrt_dom_set_innerHTML(JSContext* ctx, JSValueConst this_val, JSValueConst val) {
  JSRTDomNode* n = jsrt_dom_unwrap(ctx, this_val);
  if (!n) return JS_UNDEFINED;
  const char* html = JS_ToCString(ctx, val);
  if (!html) return JS_EXCEPTION;
  /* clear children */
  while (n->first_child) {
    JSRTDomNode* c = n->first_child;
    JSRT_DomRemove(JS_GetRuntime(ctx), c);
    jsrt_dom_orphan((JSRT_Runtime*)JS_GetContextOpaque(ctx), c);
  }
  size_t len = strlen(html);
  /* Full documents (with <html>/<!doctype>) parse directly; only fragments
   * need a <body> wrapper. Wrapping a full doc corrupts the tree. */
  bool is_full = (strncasecmp(html, "<!doctype", 9) == 0) ||
                 strstr(html, "<html") != NULL || strstr(html, "<HTML") != NULL;
  char* wrapped = NULL;
  size_t parse_len = len;
  const char* parse_src = html;
  if (!is_full) {
    wrapped = (char*)malloc(len + 13);
    if (wrapped) {
      memcpy(wrapped, "<body>", 6);
      memcpy(wrapped + 6, html, len);
      memcpy(wrapped + 6 + len, "</body>", 7);
      parse_src = wrapped; parse_len = len + 13;
    }
  }
  {
    JSRTDomNode* frag = JSRT_HtmlParse(JS_GetRuntime(ctx), parse_src, parse_len);
    free(wrapped);
    if (frag) {
      JSRTDomNode* body = NULL;
      for (JSRTDomNode* c = frag->first_child; c; c = c->next) {
        if (JSRT_DomIsTag(c, "body")) { body = c; break; }
      }
      if (body) {
        while (body->first_child) {
          JSRTDomNode* c = body->first_child;
          JSRT_DomRemove(JS_GetRuntime(ctx), c);  /* detach cleanly from body */
          JSRT_DomAppend(JS_GetRuntime(ctx), n, c);
        }
      }
      JSRT_DomFree(JS_GetRuntime(ctx), frag);
    }
  }
  JS_FreeCString(ctx, html);
  return JS_UNDEFINED;
}

static JSValue jsrt_dom_get_outerHTML(JSContext* ctx, JSValueConst this_val) {
  JSRTDomNode* n = jsrt_dom_unwrap(ctx, this_val);
  if (!n) return JS_NewString(ctx, "");
  char* html = JSRT_DomOuterHTML(n);
  JSValue r = JS_NewString(ctx, html ? html : "");
  free(html);
  return r;
}

static JSValue jsrt_dom_get_textContent(JSContext* ctx, JSValueConst this_val) {
  JSRTDomNode* n = jsrt_dom_unwrap(ctx, this_val);
  if (!n) return JS_NewString(ctx, "");
  char* t = JSRT_DomTextContent(n);
  JSValue r = JS_NewString(ctx, t ? t : "");
  free(t);
  return r;
}

static JSValue jsrt_dom_set_textContent(JSContext* ctx, JSValueConst this_val, JSValueConst val) {
  JSRTDomNode* n = jsrt_dom_unwrap(ctx, this_val);
  if (!n) return JS_UNDEFINED;
  const char* s = JS_ToCString(ctx, val);
  if (!s) return JS_EXCEPTION;
  while (n->first_child) {
    JSRTDomNode* c = n->first_child;
    JSRT_DomRemove(JS_GetRuntime(ctx), c);
    jsrt_dom_orphan((JSRT_Runtime*)JS_GetContextOpaque(ctx), c);
  }
  /* For Element/Document, textContent writes a TEXT child (getter reads children).
   * For TEXT/COMMENT nodes, write the node's own text directly. */
  if (n->kind == JSRT_DOM_NODE_TEXT || n->kind == JSRT_DOM_NODE_COMMENT) {
    JSRT_DomSetText(JS_GetRuntime(ctx), n, s);
  } else if (s && *s) {
    JSRTDomNode* t = JSRT_DomNew(JS_GetRuntime(ctx), JSRT_DOM_NODE_TEXT, NULL, s);
    if (t) JSRT_DomAppend(JS_GetRuntime(ctx), n, t);
  }
  JS_FreeCString(ctx, s);
  return JS_UNDEFINED;
}

static JSValue jsrt_dom_get_children(JSContext* ctx, JSValueConst this_val) {
  JSRTDomNode* n = jsrt_dom_unwrap(ctx, this_val);
  JSValue arr = JS_NewArray(ctx);
  if (!n) return arr;
  uint32_t i = 0;
  for (JSRTDomNode* c = n->first_child; c; c = c->next) {
    if (c->kind == JSRT_DOM_NODE_ELEMENT)
      JS_SetPropertyUint32(ctx, arr, i++, jsrt_dom_wrap(ctx, c));
  }
  return arr;
}

static JSValue jsrt_dom_get_childNodes(JSContext* ctx, JSValueConst this_val) {
  JSRTDomNode* n = jsrt_dom_unwrap(ctx, this_val);
  JSValue arr = JS_NewArray(ctx);
  if (!n) return arr;
  uint32_t i = 0;
  for (JSRTDomNode* c = n->first_child; c; c = c->next)
    JS_SetPropertyUint32(ctx, arr, i++, jsrt_dom_wrap(ctx, c));
  return arr;
}

static JSValue jsrt_dom_get_parentNode(JSContext* ctx, JSValueConst this_val) {
  JSRTDomNode* n = jsrt_dom_unwrap(ctx, this_val);
  if (!n || !n->parent) return JS_NULL;
  return jsrt_dom_wrap(ctx, n->parent);
}

static JSValue jsrt_dom_get_firstChild(JSContext* ctx, JSValueConst this_val) {
  JSRTDomNode* n = jsrt_dom_unwrap(ctx, this_val);
  if (!n || !n->first_child) return JS_NULL;
  return jsrt_dom_wrap(ctx, n->first_child);
}

static JSValue jsrt_dom_get_lastChild(JSContext* ctx, JSValueConst this_val) {
  JSRTDomNode* n = jsrt_dom_unwrap(ctx, this_val);
  if (!n || !n->last_child) return JS_NULL;
  return jsrt_dom_wrap(ctx, n->last_child);
}

/* ---- Node/Element methods ---- */
static JSValue jsrt_dom_appendChild(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRTDomNode* n = jsrt_dom_unwrap(ctx, this_val);
  JSRTDomNode* child = argc > 0 ? jsrt_dom_unwrap(ctx, argv[0]) : NULL;
  if (!n || !child) return JS_NULL;
  JSRT_DomAppend(JS_GetRuntime(ctx), n, child);
  return JS_DupValue(ctx, argv[0]);
}

static JSValue jsrt_dom_removeChild(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRTDomNode* n = jsrt_dom_unwrap(ctx, this_val);
  JSRTDomNode* child = argc > 0 ? jsrt_dom_unwrap(ctx, argv[0]) : NULL;
  if (!n || !child) return JS_NULL;
  JSRT_DomRemove(JS_GetRuntime(ctx), child);
  return JS_DupValue(ctx, argv[0]);
}

static JSValue jsrt_dom_insertBefore(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRTDomNode* n = jsrt_dom_unwrap(ctx, this_val);
  JSRTDomNode* child = argc > 0 ? jsrt_dom_unwrap(ctx, argv[0]) : NULL;
  JSRTDomNode* ref = argc > 1 ? jsrt_dom_unwrap(ctx, argv[1]) : NULL;
  if (!n || !child) return JS_NULL;
  JSRT_DomInsertBefore(JS_GetRuntime(ctx), n, child, ref);
  return JS_DupValue(ctx, argv[0]);
}

static JSValue jsrt_dom_getAttribute(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRTDomNode* n = jsrt_dom_unwrap(ctx, this_val);
  if (!n || argc < 1) return JS_NULL;
  const char* name = JS_ToCString(ctx, argv[0]);
  if (!name) return JS_EXCEPTION;
  const char* v = JSRT_DomGetAttr(n, name);
  JSValue r = v ? JS_NewString(ctx, v) : JS_NULL;
  JS_FreeCString(ctx, name);
  return r;
}

static JSValue jsrt_dom_setAttribute(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRTDomNode* n = jsrt_dom_unwrap(ctx, this_val);
  if (!n || argc < 2) return JS_UNDEFINED;
  const char* name = JS_ToCString(ctx, argv[0]);
  const char* val = JS_ToCString(ctx, argv[1]);
  if (name && val) JSRT_DomSetAttr(JS_GetRuntime(ctx), n, name, val);
  if (name) JS_FreeCString(ctx, name);
  if (val) JS_FreeCString(ctx, val);
  return JS_UNDEFINED;
}

static JSValue jsrt_dom_removeAttribute(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRTDomNode* n = jsrt_dom_unwrap(ctx, this_val);
  if (!n || argc < 1) return JS_UNDEFINED;
  const char* name = JS_ToCString(ctx, argv[0]);
  if (name) { JSRT_DomRemoveAttr(JS_GetRuntime(ctx), n, name); JS_FreeCString(ctx, name); }
  return JS_UNDEFINED;
}

static JSValue jsrt_dom_hasAttribute(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRTDomNode* n = jsrt_dom_unwrap(ctx, this_val);
  if (!n || argc < 1) return JS_FALSE;
  const char* name = JS_ToCString(ctx, argv[0]);
  bool has = name && JSRT_DomGetAttr(n, name);
  if (name) JS_FreeCString(ctx, name);
  return JS_NewBool(ctx, has);
}

static JSValue jsrt_dom_getElementsByTagName(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRTDomNode* n = jsrt_dom_unwrap(ctx, this_val);
  JSValue arr = JS_NewArray(ctx);
  if (!n || argc < 1) return arr;
  const char* tag = JS_ToCString(ctx, argv[0]);
  if (!tag) return arr;
  JSRTDomNode** found = NULL;
  size_t count = 0, cap = 0;
  /* collect by tag recursively */
  /* reuse querySelectorAll by building a tag selector (safe: tags are simple names) */
  char* sel = (char*)malloc(strlen(tag) + 1);
  if (sel) {
    strcpy(sel, tag);
    count = JSRT_DomQuerySelectorAll(n, sel, &found);
    free(sel);
  }
  for (size_t i = 0; i < count; i++) JS_SetPropertyUint32(ctx, arr, (uint32_t)i, jsrt_dom_wrap(ctx, found[i]));
  free(found);
  JS_FreeCString(ctx, tag);
  return arr;
}

static JSValue jsrt_dom_querySelector(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRTDomNode* n = jsrt_dom_unwrap(ctx, this_val);
  if (!n || argc < 1) return JS_NULL;
  const char* sel = JS_ToCString(ctx, argv[0]);
  if (!sel) return JS_EXCEPTION;
  JSRTDomNode* r = JSRT_DomQuerySelector(n, sel);
  JSValue out = r ? jsrt_dom_wrap(ctx, r) : JS_NULL;
  JS_FreeCString(ctx, sel);
  return out;
}

static JSValue jsrt_dom_querySelectorAll(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRTDomNode* n = jsrt_dom_unwrap(ctx, this_val);
  JSValue arr = JS_NewArray(ctx);
  if (!n || argc < 1) return arr;
  const char* sel = JS_ToCString(ctx, argv[0]);
  if (!sel) return arr;
  JSRTDomNode** found = NULL;
  size_t count = JSRT_DomQuerySelectorAll(n, sel, &found);
  for (size_t i = 0; i < count; i++) JS_SetPropertyUint32(ctx, arr, (uint32_t)i, jsrt_dom_wrap(ctx, found[i]));
  free(found);
  JS_FreeCString(ctx, sel);
  return arr;
}

static JSValue jsrt_dom_getElementById(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRTDomNode* n = jsrt_dom_unwrap(ctx, this_val);
  if (!n || argc < 1) return JS_NULL;
  const char* id = JS_ToCString(ctx, argv[0]);
  if (!id) return JS_EXCEPTION;
  JSRTDomNode* r = JSRT_DomGetElementById(n, id);
  JSValue out = r ? jsrt_dom_wrap(ctx, r) : JS_NULL;
  JS_FreeCString(ctx, id);
  return out;
}

static JSValue jsrt_dom_getElementsByClassName(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRTDomNode* n = jsrt_dom_unwrap(ctx, this_val);
  JSValue arr = JS_NewArray(ctx);
  if (!n || argc < 1) return arr;
  const char* cls = JS_ToCString(ctx, argv[0]);
  if (!cls) return arr;
  size_t cl = strlen(cls);
  char* sel = (char*)malloc(cl + 2);
  if (sel) {
    sel[0] = '.'; memcpy(sel + 1, cls, cl); sel[cl+1] = 0;
    JSRTDomNode** found = NULL;
    size_t count = JSRT_DomQuerySelectorAll(n, sel, &found);
    for (size_t i = 0; i < count; i++) JS_SetPropertyUint32(ctx, arr, (uint32_t)i, jsrt_dom_wrap(ctx, found[i]));
    free(found);
    free(sel);
  }
  JS_FreeCString(ctx, cls);
  return arr;
}

/* Document.createTextNode / createElement */
static JSValue jsrt_dom_createTextNode(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  (void)this_val;
  const char* text = argc > 0 ? JS_ToCString(ctx, argv[0]) : "";
  if (!text) return JS_EXCEPTION;
  JSRTDomNode* node = JSRT_DomNew(JS_GetRuntime(ctx), JSRT_DOM_NODE_TEXT, NULL, text);
  JS_FreeCString(ctx, text);
  return node ? jsrt_dom_wrap(ctx, node) : JS_EXCEPTION;
}

static JSValue jsrt_dom_createElement(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  (void)this_val;
  if (argc < 1) return JS_EXCEPTION;
  const char* tag = JS_ToCString(ctx, argv[0]);
  if (!tag) return JS_EXCEPTION;
  JSRTDomNode* node = JSRT_DomNew(JS_GetRuntime(ctx), JSRT_DOM_NODE_ELEMENT, tag, NULL);
  JS_FreeCString(ctx, tag);
  return node ? jsrt_dom_wrap(ctx, node) : JS_EXCEPTION;
}

static JSValue jsrt_dom_get_docElement(JSContext* ctx, JSValueConst this_val) {
  JSRTDomNode* n = jsrt_dom_unwrap(ctx, this_val);
  (void)n;
  JSRTDomState* st = JSRT_DomGetState((JSRT_Runtime*)JS_GetContextOpaque(ctx));
  if (!st || !st->document) return JS_NULL;
  JSRTDomNode* html = JSRT_DomQuerySelector(st->document, "html");
  return html ? jsrt_dom_wrap(ctx, html) : JS_NULL;
}

static JSValue jsrt_dom_get_body(JSContext* ctx, JSValueConst this_val) {
  (void)this_val;
  JSRTDomState* st = JSRT_DomGetState((JSRT_Runtime*)JS_GetContextOpaque(ctx));
  if (!st || !st->body) return JS_NULL;
  return jsrt_dom_wrap(ctx, st->body);
}

static JSValue jsrt_dom_get_head(JSContext* ctx, JSValueConst this_val) {
  (void)this_val;
  JSRTDomState* st = JSRT_DomGetState((JSRT_Runtime*)JS_GetContextOpaque(ctx));
  if (!st || !st->head) return JS_NULL;
  return jsrt_dom_wrap(ctx, st->head);
}

static JSValue jsrt_dom_get_title(JSContext* ctx, JSValueConst this_val) {
  (void)this_val;
  JSRTDomState* st = JSRT_DomGetState((JSRT_Runtime*)JS_GetContextOpaque(ctx));
  if (!st || !st->document) return JS_NewString(ctx, "");
  JSRTDomNode* title = JSRT_DomQuerySelector(st->document, "title");
  if (!title) return JS_NewString(ctx, "");
  char* t = JSRT_DomTextContent(title);
  JSValue r = JS_NewString(ctx, t ? t : "");
  free(t);
  return r;
}

/* Register a getter/setter/method on a prototype object. */
static void dom_proto_get(JSContext* ctx, JSValue proto, const char* name, JSCFunction* getter) {
  JSValue fn = JS_NewCFunction2(ctx, getter, name, 0, JS_CFUNC_getter, 0);
  JSAtom atom = JS_NewAtom(ctx, name);
  JS_DefinePropertyGetSet(ctx, proto, atom, fn, JS_UNDEFINED, JS_PROP_CONFIGURABLE);
  JS_FreeAtom(ctx, atom);
}
static void dom_proto_getset(JSContext* ctx, JSValue proto, const char* name, JSCFunction* getter, JSCFunction* setter) {
  JSValue g = JS_NewCFunction2(ctx, getter, name, 0, JS_CFUNC_getter, 0);
  JSValue s = JS_NewCFunction2(ctx, setter, name, 1, JS_CFUNC_setter, 0);
  JSAtom atom = JS_NewAtom(ctx, name);
  JS_DefinePropertyGetSet(ctx, proto, atom, g, s, JS_PROP_CONFIGURABLE);
  JS_FreeAtom(ctx, atom);
}
static void dom_proto_method(JSContext* ctx, JSValue proto, const char* name, JSCFunction* fn, int len) {
  JS_SetPropertyStr(ctx, proto, name, JS_NewCFunction(ctx, fn, name, len));
}

/* Build (or rebuild) the JS `document` object from the active DOM state. */
void JSRT_DomSetDocument(JSRT_Runtime* rt, JSRTDomNode* doc) {
  JSContext* ctx = rt->ctx;
  if (!rt->dom_state) rt->dom_state = (JSRTDomState*)calloc(1, sizeof(JSRTDomState));
  JSRTDomState* st = (JSRTDomState*)rt->dom_state;
  if (!JS_IsUndefined(st->document_obj)) {
    JS_FreeValue(ctx, st->document_obj);
    st->document_obj = JS_UNDEFINED;
  }
  /* Always maintain a live (possibly empty) Document object so document.write()
   * and other DOM APIs are callable before any page is parsed. */
  if (!doc) doc = JSRT_DomNew(JS_GetRuntime(ctx), JSRT_DOM_NODE_DOCUMENT, "#document", NULL);
  st->document = doc;
  st->head = NULL; st->body = NULL;
  if (doc) {
    st->head = JSRT_DomQuerySelector(doc, "head");
    st->body = JSRT_DomQuerySelector(doc, "body");
  }
  st->document_obj = jsrt_dom_wrap(ctx, doc);
  JS_SetPropertyStr(ctx, rt->global, "document", JS_DupValue(ctx, st->document_obj));
}

/* Register DOM Node/Element/Document bindings + document/window globals.
 * Called at the end of JSRT_RuntimeSetupStdDOM. */
void JSRT_SetupDomBindings(JSRT_Runtime* rt) {
  JSContext* ctx = rt->ctx;

  JS_NewClassID(&JSRT_DomNodeClassID);
  JS_NewClass(rt->rt, JSRT_DomNodeClassID, &JSRT_DomNodeClass);

  JSValue proto = JS_NewObject(ctx);
  /* Node properties */
  dom_proto_get(ctx, proto, "nodeType", jsrt_dom_get_nodeType);
  dom_proto_get(ctx, proto, "nodeName", jsrt_dom_get_nodeName);
  dom_proto_get(ctx, proto, "nodeValue", jsrt_dom_get_nodeValue);
  dom_proto_get(ctx, proto, "parentNode", jsrt_dom_get_parentNode);
  dom_proto_get(ctx, proto, "firstChild", jsrt_dom_get_firstChild);
  dom_proto_get(ctx, proto, "lastChild", jsrt_dom_get_lastChild);
  dom_proto_get(ctx, proto, "childNodes", jsrt_dom_get_childNodes);
  dom_proto_get(ctx, proto, "children", jsrt_dom_get_children);
  /* Element/Document properties */
  dom_proto_get(ctx, proto, "tagName", jsrt_dom_get_tagName);
  dom_proto_getset(ctx, proto, "id", jsrt_dom_get_id, jsrt_dom_set_id);
  dom_proto_getset(ctx, proto, "className", jsrt_dom_get_className, jsrt_dom_set_className);
  dom_proto_getset(ctx, proto, "innerHTML", jsrt_dom_get_innerHTML, jsrt_dom_set_innerHTML);
  dom_proto_get(ctx, proto, "outerHTML", jsrt_dom_get_outerHTML);
  dom_proto_getset(ctx, proto, "textContent", jsrt_dom_get_textContent, jsrt_dom_set_textContent);
  /* Document properties (on same proto; safe, harmless on Element) */
  dom_proto_get(ctx, proto, "documentElement", jsrt_dom_get_docElement);
  dom_proto_get(ctx, proto, "body", jsrt_dom_get_body);
  dom_proto_get(ctx, proto, "head", jsrt_dom_get_head);
  dom_proto_get(ctx, proto, "title", jsrt_dom_get_title);
  /* methods */
  dom_proto_method(ctx, proto, "appendChild", jsrt_dom_appendChild, 1);
  dom_proto_method(ctx, proto, "removeChild", jsrt_dom_removeChild, 1);
  dom_proto_method(ctx, proto, "insertBefore", jsrt_dom_insertBefore, 2);
  dom_proto_method(ctx, proto, "getAttribute", jsrt_dom_getAttribute, 1);
  dom_proto_method(ctx, proto, "setAttribute", jsrt_dom_setAttribute, 2);
  dom_proto_method(ctx, proto, "removeAttribute", jsrt_dom_removeAttribute, 1);
  dom_proto_method(ctx, proto, "hasAttribute", jsrt_dom_hasAttribute, 1);
  dom_proto_method(ctx, proto, "getElementsByTagName", jsrt_dom_getElementsByTagName, 1);
  dom_proto_method(ctx, proto, "getElementsByClassName", jsrt_dom_getElementsByClassName, 1);
  dom_proto_method(ctx, proto, "querySelector", jsrt_dom_querySelector, 1);
  dom_proto_method(ctx, proto, "querySelectorAll", jsrt_dom_querySelectorAll, 1);
  dom_proto_method(ctx, proto, "getElementById", jsrt_dom_getElementById, 1);
  dom_proto_method(ctx, proto, "createElement", jsrt_dom_createElement, 1);
  dom_proto_method(ctx, proto, "createTextNode", jsrt_dom_createTextNode, 1);
  dom_proto_method(ctx, proto, "write", jsrt_dom_document_write, 1);
  JSRT_DomRegisterExtraMethods(ctx, proto);

  JS_SetClassProto(ctx, JSRT_DomNodeClassID, proto);

  /* Element / HTMLElement constructors (createElement-style; mostly for instanceof) */
  JSValue element_ctor = JS_NewCFunction2(ctx, jsrt_dom_createElement, "Element", 1, JS_CFUNC_constructor, 0);
  JS_SetPropertyStr(ctx, rt->global, "Element", element_ctor);
  JSValue node_ctor = JS_NewCFunction(ctx, jsrt_dom_createElement, "Node", 1);
  JS_SetPropertyStr(ctx, rt->global, "Node", node_ctor);

  /* document + window */
  JSRT_DomSetDocument(rt, NULL);
  /* window aliases: window/self refer to globalThis */
  JSValue g = JS_GetGlobalObject(ctx);
  JS_SetPropertyStr(ctx, g, "window", JS_DupValue(ctx, g));
  JS_SetPropertyStr(ctx, g, "self", JS_DupValue(ctx, g));
  JS_FreeValue(ctx, g);

  JSRT_DomRegisterExtraGlobals(ctx, rt);

  /* Inject pure-JS headless page loader (jsrt.loadPage / jsrt.getMediaUrls). */
  {
    JSValue loader = JS_Eval(ctx, JSRT_BROWSER_LOADER_JS, strlen(JSRT_BROWSER_LOADER_JS),
                             "<browser-loader>", JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(loader)) {
      JS_FreeValue(ctx, loader);
    } else {
      JS_FreeValue(ctx, loader);
    }
  }
}

/* document.write(html): parse HTML into the active document (headless page load). */
static JSValue jsrt_dom_document_write(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  (void)this_val;
  JSRT_Runtime* jrt = (JSRT_Runtime*)JS_GetContextOpaque(ctx);
  if (!jrt || argc < 1) return JS_UNDEFINED;
  JSValue strv = JS_ToString(ctx, argv[0]);
  if (JS_IsException(strv)) return JS_EXCEPTION;
  const char* html = JS_ToCString(ctx, strv);
  JS_FreeValue(ctx, strv);
  if (!html) return JS_EXCEPTION;
  JSRTDomState* st = JSRT_DomGetState(jrt);
  /* If a main document with body already exists, document.write() during load
   * appends to the body (browser behavior); a document.open()/first write replaces. */
  if (st && st->document && st->body) {
    /* Parse as fragment and move children into body. */
    JSRTDomNode* frag = JSRT_HtmlParse(JS_GetRuntime(ctx), html, strlen(html));
    if (frag) {
      JSRTDomNode* fbody = JSRT_DomQuerySelector(frag, "body");
      JSRTDomNode* src = fbody ? fbody : frag;
      while (src->first_child) {
        JSRTDomNode* c = src->first_child;
        JSRT_DomRemove(JS_GetRuntime(ctx), c);
        JSRT_DomAppend(JS_GetRuntime(ctx), st->body, c);
      }
      JSRT_DomFree(JS_GetRuntime(ctx), frag);
    }
  } else {
    JSRTDomNode* doc = JSRT_HtmlParse(JS_GetRuntime(ctx), html, strlen(html));
    if (!doc) { JS_FreeCString(ctx, html); return JS_EXCEPTION; }
    JSRT_DomSetDocument(jrt, doc);
  }
  JS_FreeCString(ctx, html);
  return JS_UNDEFINED;
}

/* setters for id / className */
static JSValue jsrt_dom_set_id(JSContext* ctx, JSValueConst this_val, JSValueConst val) {
  JSRTDomNode* n = jsrt_dom_unwrap(ctx, this_val);
  if (!n) return JS_UNDEFINED;
  const char* s = JS_ToCString(ctx, val);
  if (!s) return JS_EXCEPTION;
  JSRT_DomSetAttr(JS_GetRuntime(ctx), n, "id", s);
  JS_FreeCString(ctx, s);
  return JS_UNDEFINED;
}
static JSValue jsrt_dom_set_className(JSContext* ctx, JSValueConst this_val, JSValueConst val) {
  JSRTDomNode* n = jsrt_dom_unwrap(ctx, this_val);
  if (!n) return JS_UNDEFINED;
  const char* s = JS_ToCString(ctx, val);
  if (!s) return JS_EXCEPTION;
  JSRT_DomSetAttr(JS_GetRuntime(ctx), n, "class", s);
  JS_FreeCString(ctx, s);
  return JS_UNDEFINED;
}

/* ---- Additional DOM methods needed by page libraries (jQuery etc.) ---- */

static bool dom_is_ancestor_of(const JSRTDomNode* anc, const JSRTDomNode* n) {
  for (const JSRTDomNode* p = n ? n->parent : NULL; p; p = p->parent) {
    if (p == anc) return true;
  }
  return false;
}

/* DOMNode.compareDocumentPosition: 1=DISCONNECTED 2=PRECEDING 4=FOLLOWING
 * 8=CONTAINS 16=CONTAINED_BY. */
static JSValue jsrt_dom_compareDocumentPosition(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRTDomNode* n = jsrt_dom_unwrap(ctx, this_val);
  JSRTDomNode* other = argc > 0 ? jsrt_dom_unwrap(ctx, argv[0]) : NULL;
  if (!n || !other) return JS_NewInt32(ctx, 1);
  if (n == other) return JS_NewInt32(ctx, 0);
  if (dom_is_ancestor_of(n, other)) return JS_NewInt32(ctx, 8 | 4); /* contains + following */
  if (dom_is_ancestor_of(other, n)) return JS_NewInt32(ctx, 16 | 2); /* contained + preceding */
  /* document order: find common ancestor, compare sibling positions */
  const JSRTDomNode* a = n, *b = other;
  while (a->parent) a = a->parent;
  const JSRTDomNode* broot = b; while (broot->parent) broot = broot->parent;
  if (a != broot) return JS_NewInt32(ctx, 1);
  /* compare via preorder traversal */
  int order = 0;
  const JSRTDomNode* cur = NULL;
  /* walk root subtree, set -1 when n seen, +1 when other seen */
  /* simple recursive marker via stack-less approach: use document order compare by depth-first indices */
  /* find first of n/other in DFS from root */
  bool found_n = false, found_other = false;
  /* iterative DFS */
  const JSRTDomNode* stack[512]; int sp = 0; stack[sp++] = a;
  while (sp > 0) {
    const JSRTDomNode* x = stack[--sp];
    if (x == n) { found_n = true; if (found_other) { order = 2; break; } }
    if (x == other) { found_other = true; if (found_n) { order = 4; break; } }
    for (const JSRTDomNode* c = x->last_child; c; c = c->prev) if (sp < 512) stack[sp++] = c;
  }
  if (order == 0 && found_n) order = 4;
  return JS_NewInt32(ctx, order ? order : 2);
}

static JSValue jsrt_dom_contains(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRTDomNode* n = jsrt_dom_unwrap(ctx, this_val);
  JSRTDomNode* other = argc > 0 ? jsrt_dom_unwrap(ctx, argv[0]) : NULL;
  if (!n || !other) return JS_FALSE;
  if (n == other) return JS_TRUE;
  return JS_NewBool(ctx, dom_is_ancestor_of(n, other));
}

static JSValue jsrt_dom_hasChildNodes(JSContext* ctx, JSValueConst this_val) {
  JSRTDomNode* n = jsrt_dom_unwrap(ctx, this_val);
  return JS_NewBool(ctx, n && n->first_child);
}

static JSValue jsrt_dom_createDocumentFragment(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  (void)this_val; (void)argc; (void)argv;
  JSRTDomNode* node = JSRT_DomNew(JS_GetRuntime(ctx), JSRT_DOM_NODE_ELEMENT, "#fragment", NULL);
  return node ? jsrt_dom_wrap(ctx, node) : JS_EXCEPTION;
}

/* Register extra methods (called from JSRT_SetupDomBindings tail via late hook). */
void JSRT_DomRegisterExtraMethods(JSContext* ctx, JSValue proto) {
  dom_proto_method(ctx, proto, "compareDocumentPosition", jsrt_dom_compareDocumentPosition, 1);
  dom_proto_method(ctx, proto, "contains", jsrt_dom_contains, 1);
  dom_proto_method(ctx, proto, "hasChildNodes", jsrt_dom_hasChildNodes, 0);
  dom_proto_method(ctx, proto, "createDocumentFragment", jsrt_dom_createDocumentFragment, 0);
  dom_proto_method(ctx, proto, "createComment", jsrt_dom_createComment, 1);
}

static JSValue jsrt_dom_createComment(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  (void)this_val;
  const char* text = argc > 0 ? JS_ToCString(ctx, argv[0]) : "";
  if (!text) return JS_EXCEPTION;
  JSRTDomNode* node = JSRT_DomNew(JS_GetRuntime(ctx), JSRT_DOM_NODE_COMMENT, NULL, text);
  JS_FreeCString(ctx, text);
  return node ? jsrt_dom_wrap(ctx, node) : JS_EXCEPTION;
}

/* document.cookie (simple in-memory string store) */
static JSValue jsrt_dom_get_cookie(JSContext* ctx, JSValueConst this_val) {
  (void)this_val;
  JSRT_Runtime* jrt = (JSRT_Runtime*)JS_GetContextOpaque(ctx);
  JSRTDomState* st = jrt ? JSRT_DomGetState(jrt) : NULL;
  return JS_NewString(ctx, (st && st->cookie) ? st->cookie : "");
}
static JSValue jsrt_dom_set_cookie(JSContext* ctx, JSValueConst this_val, JSValueConst val) {
  (void)this_val;
  JSRT_Runtime* jrt = (JSRT_Runtime*)JS_GetContextOpaque(ctx);
  if (!jrt) return JS_UNDEFINED;
  if (!jrt->dom_state) jrt->dom_state = calloc(1, sizeof(JSRTDomState));
  JSRTDomState* st = (JSRTDomState*)jrt->dom_state;
  const char* s = JS_ToCString(ctx, val);
  if (!s) return JS_EXCEPTION;
  /* naive: keep last cookie string (enough for scripts that write/read own cookie) */
  free(st->cookie);
  st->cookie = jsrt_dom_strdup(s);
  JS_FreeCString(ctx, s);
  return JS_UNDEFINED;
}

/* Image constructor: new Image() -> HTMLImageElement-like object (a DOM element). */
static JSValue jsrt_dom_Image_ctor(JSContext* ctx, JSValueConst new_target, int argc, JSValueConst* argv) {
  (void)new_target;
  JSRTDomNode* node = JSRT_DomNew(JS_GetRuntime(ctx), JSRT_DOM_NODE_ELEMENT, "img", NULL);
  if (!node) return JS_EXCEPTION;
  if (argc > 0 && JS_IsNumber(argv[0])) {
    char buf[32]; snprintf(buf, sizeof(buf), "%d", (int)JS_ToInt32(ctx, NULL, argv[0]));
    JSRT_DomSetAttr(JS_GetRuntime(ctx), node, "width", buf);
  }
  if (argc > 1 && JS_IsNumber(argv[1])) {
    char buf[32]; snprintf(buf, sizeof(buf), "%d", (int)JS_ToInt32(ctx, NULL, argv[1]));
    JSRT_DomSetAttr(JS_GetRuntime(ctx), node, "height", buf);
  }
  return jsrt_dom_wrap(ctx, node);
}

void JSRT_DomRegisterExtraGlobals(JSContext* ctx, JSRT_Runtime* rt) {
  JSValue proto = JS_GetClassProto(ctx, JSRT_DomNodeClassID);
  dom_proto_getset(ctx, proto, "cookie", jsrt_dom_get_cookie, jsrt_dom_set_cookie);
  JS_SetPropertyStr(ctx, rt->global, "Image",
                    JS_NewCFunction2(ctx, jsrt_dom_Image_ctor, "Image", 0, JS_CFUNC_constructor, 0));
}
