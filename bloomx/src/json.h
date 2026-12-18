/*
 * bloomx/json.h — JSON parse/stringify entry points.
 *
 * The parser returns success/failure plus a message; it never longjmps.  The
 * VM handler turns a failure into a normal catchable BloomX runtime error.
 *
 * Duplicate object keys (BloomX extension):
 *   permissive mode (strict = 0) keeps every occurrence.  The first stays under
 *   the original key; later ones are stored as "~bx_json_dup_<n>_<key>" and a
 *   warning is reported through the optional callback.  Real keys that begin
 *   with the reserved "~bx_json_" prefix are escaped as "~bx_json_esc_<key>"
 *   so tags can never collide with user keys.  stringify() reverses both forms,
 *   so permissive round-trips reproduce the original duplicate-key shape.
 *   strict mode (strict != 0) raises an error on any duplicate.
 *
 * See LANGUAGE.md ("json.*") for the user-facing description.
 */

#ifndef BX_JSON_H
#define BX_JSON_H

#include <stddef.h>
#include "value.h"

#define BX_JSON_PREFIX      "~bx_json_"
#define BX_JSON_DUP_PREFIX  "~bx_json_dup_"
#define BX_JSON_ESC_PREFIX  "~bx_json_esc_"

/* Parse one JSON document.  On success returns 1 and stores the value in *out.
   On failure returns 0, leaves *out as none, and writes a message into err. */
int bx_json_parse(const char *text, size_t len, int strict,
                  BloomValue *out, char *err, size_t err_cap,
                  void (*warn)(const char *msg));

/* Serialize a BloomX value.  On success returns 1 and stores a malloc'd string
   in *out (caller frees).  On failure returns 0 with a message in err. */
int bx_json_stringify(BloomValue value, char **out,
                      char *err, size_t err_cap);

#endif /* BX_JSON_H */
