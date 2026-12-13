#ifndef JSRT_STD_DOM_H
#define JSRT_STD_DOM_H

#include "../runtime.h"

// Setup DOM-related APIs (DOMException + document/window/DOM tree)
void JSRT_RuntimeSetupStdDOM(JSRT_Runtime* rt);

/* ---- Lightweight DOM tree (jsrt-native, no glib) ---- */
typedef enum {
  JSRT_DOM_NODE_DOCUMENT = 0,
  JSRT_DOM_NODE_DOCTYPE,
  JSRT_DOM_NODE_ELEMENT,
  JSRT_DOM_NODE_TEXT,
  JSRT_DOM_NODE_COMMENT,
} JSRTDomNodeKind;

typedef struct JSRTDomAttr {
  char* name;   /* lower-cased */
  char* value;
  struct JSRTDomAttr* next;
} JSRTDomAttr;

typedef struct JSRTDomNode {
  JSRTDomNodeKind kind;
  char* name;          /* element tag / doctype name / NULL */
  char* text;          /* text/comment content / NULL */
  JSRTDomAttr* attrs;
  struct JSRTDomNode* parent;
  struct JSRTDomNode* first_child;
  struct JSRTDomNode* last_child;
  struct JSRTDomNode* prev;
  struct JSRTDomNode* next;
  JSValue wrapper;     /* cached JS wrapper, JS_UNDEFINED if none */
  bool script_executed;/* <script> executed flag */
} JSRTDomNode;

typedef struct JSRTDomOrphan {
  JSRTDomNode* node;
  struct JSRTDomOrphan* next;
} JSRTDomOrphan;

typedef struct {
  JSRTDomNode* document;
  JSRTDomNode* head;
  JSRTDomNode* body;
  JSValue document_obj;
  JSRTDomOrphan* orphans;   /* detached nodes kept alive until runtime teardown */
  char* cookie;             /* document.cookie (simple in-memory store) */
} JSRTDomState;

JSRTDomState* JSRT_DomGetState(JSRT_Runtime* rt);
void JSRT_DomFreeState(JSRT_Runtime* rt);

JSRTDomNode* JSRT_DomNew(JSRuntime* jsrt, JSRTDomNodeKind kind, const char* name, const char* text);
void JSRT_DomFree(JSRuntime* jsrt, JSRTDomNode* node);
void JSRT_DomAppend(JSRuntime* jsrt, JSRTDomNode* parent, JSRTDomNode* child);
void JSRT_DomInsertBefore(JSRuntime* jsrt, JSRTDomNode* parent, JSRTDomNode* child, JSRTDomNode* ref);
void JSRT_DomRemove(JSRuntime* jsrt, JSRTDomNode* child);
void JSRT_DomSetAttr(JSRuntime* jsrt, JSRTDomNode* el, const char* name, const char* value);
const char* JSRT_DomGetAttr(const JSRTDomNode* el, const char* name);
void JSRT_DomRemoveAttr(JSRuntime* jsrt, JSRTDomNode* el, const char* name);

JSRTDomNode* JSRT_DomGetElementById(const JSRTDomNode* root, const char* id);
JSRTDomNode* JSRT_DomQuerySelector(const JSRTDomNode* root, const char* selector);
size_t JSRT_DomQuerySelectorAll(const JSRTDomNode* root, const char* selector, JSRTDomNode*** out);
char* JSRT_DomInnerHTML(const JSRTDomNode* n);
char* JSRT_DomOuterHTML(const JSRTDomNode* n);
char* JSRT_DomTextContent(const JSRTDomNode* n);
void JSRT_DomSetText(JSRuntime* jsrt, JSRTDomNode* n, const char* text);
bool JSRT_DomIsTag(const JSRTDomNode* n, const char* tag);

/* Parse HTML into a fresh DOCUMENT node (caller frees with JSRT_DomFree). */
JSRTDomNode* JSRT_HtmlParse(JSRuntime* jsrt, const char* input, size_t len);
/* Set the active document on a runtime and rebuild JS document object. */
void JSRT_DomSetDocument(JSRT_Runtime* rt, JSRTDomNode* doc);

#endif  // JSRT_STD_DOM_H