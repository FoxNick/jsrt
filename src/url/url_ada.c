/* Ada URL (WHATWG reference implementation) backed parser for jsrt.
 *
 * Replaces the previous handwritten parse_absolute_url() from
 * parser/url_main_parser.c. Ada parses the preprocessed absolute URL and we
 * map its canonical components into the JSRT_URL contract that the rest of
 * jsrt (relative resolution, URLSearchParams, node:url, setters) consumes.
 *
 * jsrt's preprocessor (url_core.c) still owns: control-char stripping,
 * relative resolution, protocol-relative URLs, empty-URL-to-base, and the
 * Windows drive-letter / file: special cases. Only absolute parsing moves to
 * Ada. The behavior differences versus the old parser are intentional WHATWG
 * conformance fixes (IDNA hosts, IPv4 canonicalization, opaque-path
 * serialization) and are covered by the URL lanes A/B comparison.
 */
#include <stdlib.h>
#include <string.h>

#include "ada_c.h"
#include "url.h"

/* Duplicate an ada_string (length-delimited, borrowed) into a NUL-terminated
 * heap buffer matching the JSRT_URL field contract. */
static char* ada_str_dup(ada_string s) {
  char* out = (char*)malloc(s.length + 1);
  if (!out) return NULL;
  if (s.length > 0 && s.data) memcpy(out, s.data, s.length);
  out[s.length] = '\0';
  return out;
}

/* Copy an ada_owned_string (may be NULL on failure) into the JSRT_URL field. */
static int set_origin_field(JSRT_URL* u, ada_owned_string origin) {
  char* out;
  if (origin.data) {
    out = (char*)malloc(origin.length + 1);
    if (out) {
      memcpy(out, origin.data, origin.length);
      out[origin.length] = '\0';
    }
  } else {
    out = strdup("");
  }
  ada_free_owned_string(origin);
  if (!out) return -1;
  free(u->origin);
  u->origin = out;
  return 0;
}

JSRT_URL* parse_absolute_url(const char* preprocessed_url) {
  if (!preprocessed_url) return NULL;

  ada_url parsed = ada_parse(preprocessed_url, strlen(preprocessed_url));
  if (!ada_is_valid(parsed)) {
    if (parsed) ada_free(parsed);
    return NULL;
  }

  JSRT_URL* u = create_url_structure();
  if (!u) {
    ada_free(parsed);
    return NULL;
  }

  ada_string href = ada_get_href(parsed);
  ada_string protocol = ada_get_protocol(parsed);
  ada_string username = ada_get_username(parsed);
  ada_string password = ada_get_password(parsed);
  ada_string host = ada_get_host(parsed);
  ada_string hostname = ada_get_hostname(parsed);
  ada_string port = ada_get_port(parsed);
  ada_string pathname = ada_get_pathname(parsed);
  ada_string search = ada_get_search(parsed);
  ada_string hash = ada_get_hash(parsed);

  char* href_s = ada_str_dup(href);
  char* protocol_s = ada_str_dup(protocol);
  char* username_s = ada_str_dup(username);
  char* password_s = ada_str_dup(password);
  char* host_s = ada_str_dup(host);
  char* hostname_s = ada_str_dup(hostname);
  char* port_s = ada_str_dup(port);
  char* pathname_s = ada_str_dup(pathname);
  char* search_s = ada_str_dup(search);
  char* hash_s = ada_str_dup(hash);

  if (!href_s || !protocol_s || !username_s || !password_s || !host_s || !hostname_s || !port_s || !pathname_s ||
      !search_s || !hash_s) {
    free(href_s);
    free(protocol_s);
    free(username_s);
    free(password_s);
    free(host_s);
    free(hostname_s);
    free(port_s);
    free(pathname_s);
    free(search_s);
    free(hash_s);
    JSRT_FreeURL(u);
    ada_free(parsed);
    return NULL;
  }

  free(u->href);
  u->href = href_s;
  free(u->protocol);
  u->protocol = protocol_s;
  free(u->username);
  u->username = username_s;
  free(u->password);
  u->password = password_s;
  free(u->host);
  u->host = host_s;
  free(u->hostname);
  u->hostname = hostname_s;
  free(u->port);
  u->port = port_s;
  free(u->pathname);
  u->pathname = pathname_s;
  free(u->search);
  u->search = search_s;
  free(u->hash);
  u->hash = hash_s;

  if (set_origin_field(u, ada_get_origin(parsed)) != 0) {
    JSRT_FreeURL(u);
    ada_free(parsed);
    return NULL;
  }

  /* jsrt flag mapping:
   * - has_password_field: an explicit ':' separated username from password in
   *   the authority (username_end sits at the ':' / '@' boundary; a password
   *   field exists only when the ':' is strictly before the '@' position).
   * - has_authority_syntax: canonical href carries "//" after the scheme.
   * - opaque_path: WHATWG cannot-be-a-base URL (no host, path not starting
   *   with '/'), e.g. mailto:, data:, foo:bar.
   * - double_colon_at_pattern: jsrt-specific quirk not modeled by WHATWG; Ada
   *   handles those inputs per spec, so the quirk flag stays 0. */
  const ada_url_components* c = ada_get_components(parsed);
  u->has_password_field = (c->username_end + 1 < c->host_start) ? 1 : 0;
  u->has_authority_syntax =
      (strlen(u->href) > strlen(u->protocol) && strncmp(u->href + strlen(u->protocol), "//", 2) == 0) ? 1 : 0;
  u->opaque_path = (!ada_has_hostname(parsed) && u->pathname[0] != '/' && u->pathname[0] != '\0') ? 1 : 0;

  ada_free(parsed);
  return u;
}
