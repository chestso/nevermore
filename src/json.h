/* json.h - minimal JSON reader/writer
 *
 * Hand-rolled, zero-dependency, no regex. The reader is a single-pass
 * recursive descent parser producing a document tree; the writer is a
 * small serialization layer with string escaping. Enough for chat
 * completion requests, SSE deltas, tool-call arguments, and model
 * catalogs — nothing more, on purpose.
 */

#ifndef NM_JSON_H
#define NM_JSON_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum
{
    NM_JSON_NULL,
    NM_JSON_BOOL,
    NM_JSON_NUMBER,
    NM_JSON_STRING,
    NM_JSON_ARRAY,
    NM_JSON_OBJECT,
    NM_JSON_RAW /* pre-serialized JSON, embedded verbatim at dump */
} NmJsonType;

typedef struct NmJson NmJson;

NmJsonType nm_json_type(const NmJson *v);

/* Reader. Parses one JSON value from the front of text[0..len);
 * returns NULL and sets *err (a static string) on malformed input.
 * Strict per RFC 8259: raw bytes in strings must be well-formed UTF-8,
 * control characters must be escaped, numbers follow the number
 * grammar, and only whitespace may follow the value. */
NmJson *nm_json_parse(const char *text, size_t len, const char **err);

/* The KEPT parse: an object of which only the named members are
 * built — the other members' values are scanned and dropped. For a
 * document whose bulk is not wanted: the model catalog document is
 * 5.9 MB and ~50 MB of tree when built whole, and two members of it
 * are ours. The root must be an OBJECT; a NULL/empty keep set keeps
 * everything (that is nm_json_parse).
 *
 * The kept members are the only ones the reader's strictness covers
 * in full (a skipped member's strings are not UTF-8-validated and its
 * numbers are not range-checked); the STRUCTURE is strict everywhere,
 * so a malformed document is refused, not half-read. */
NmJson *nm_json_parse_kept(const char *text, size_t len,
                           const char *const *keys, size_t n_keys,
                           const char **err);
void nm_json_free(NmJson *v);

/* Object/array access; NULL when absent. */
NmJson *nm_json_get(const NmJson *obj, const char *key);
NmJson *nm_json_at(const NmJson *arr, size_t i);
size_t nm_json_len(const NmJson *arr_or_obj);
const char *nm_json_key(const NmJson *obj, size_t i); /* iterate keys */

/* Scalar access */
const char *nm_json_str(const NmJson *v); /* NULL unless NM_JSON_STRING */
int nm_json_bool(const NmJson *v);        /* 0 unless NM_JSON_BOOL */
double nm_json_num(const NmJson *v);      /* 0 unless NM_JSON_NUMBER */

/* Writer: build values, serialize. The returned string is heap-owned.
 * nm_json_dump always emits a well-formed JSON text: raw bytes in a
 * string that are not valid UTF-8 become U+FFFD, a non-finite number
 * becomes null, and a finite number is written at the shortest
 * precision that parses back to the same double (up to %.17g). The
 * number text is C-locale whatever LC_NUMERIC says, so a later
 * setlocale for localization cannot move the wire bytes. The only
 * NULL return is out of memory. */
NmJson *nm_json_new_object(void);
NmJson *nm_json_new_array(void);
NmJson *nm_json_new_string(const char *s);
NmJson *nm_json_new_number(double d);
NmJson *nm_json_new_bool(int b);
NmJson *nm_json_new_null(void);
/* A pre-serialized JSON value, embedded VERBATIM at dump time — no
 * escaping, no copy, and no validation: the bytes are the caller's
 * vouched-for JSON text. The pointer is BORROWED (the owner must
 * outlive the document), which is what makes it worth having: a
 * multi-megabyte image content part rides into the request body
 * without a per-round copy. Its one user is the image_url content
 * part, frozen at attach into the session's image store; base64's
 * alphabet (A-Z a-z 0-9 + / =) is JSON-escape-free by construction,
 * which is why verbatim is safe for it. */
NmJson *nm_json_new_raw(const char *text, size_t len);
void nm_json_set(NmJson *obj, const char *key, NmJson *v);
void nm_json_push(NmJson *arr, NmJson *v);
char *nm_json_dump(const NmJson *v);

/* Serialize `v` and APPEND it onto a caller-owned growable buffer
 * (*s, *len, *cap — the nm_json_dump shape, but reusable: the caller
 * keeps the buffer across calls). Grows geometrically, NUL-terminates,
 * returns 1 on success, 0 on out of memory (buffer left valid). This
 * is the per-event-zero-allocation seam: a streamed element is
 * serialized onto a buffer that outlives the event (the client's
 * reasoning_details accumulator) instead of a fresh dump per element. */
int nm_json_dump_append(const NmJson *v, char **s, size_t *len, size_t *cap);

/* Reflow JSON text for a reader: 2-space indent, a newline after '{',
 * '[' and ',' and before '}'/']', ": " after a key, empty "{}"/"[]" kept
 * compact, no other whitespace outside strings. Strings (and their
 * escapes) are copied byte-exact; bytes that are not structure (numbers,
 * literals, malformed input) are copied as they come — the scanner never
 * fails and no parse is performed. Appends onto a caller-owned growable
 * buffer (*s, *len, *cap — the nm_json_dump_append shape, NUL-terminated
 * on success) and stops when *len reaches max_out (0 = no cap) with
 * input left. Returns 1 when the cap cut it, 0 when the whole input was
 * written, -1 on out of memory (buffer left valid, *len restored). */
int nm_json_pretty(const char *json, size_t len, size_t max_out, char **s,
                   size_t *out_len, size_t *cap);

#ifdef __cplusplus
}
#endif

#endif // NM_JSON_H
