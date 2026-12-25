/* bxcache.h — compiled-program cache (.bxc files).
 *
 * On a cache hit the front end skips lexing and parsing: it loads the stored
 * AST, validates it against the current source bytes, and hands it to the
 * normal compiler.  Compilation (bytecode, constant pool, JIT site runners,
 * function-body AST copies) always runs from that AST, so a cached run is
 * identical to a fresh one: same bytecode, same JIT behaviour, same error
 * positions, same disassembly.  This is why the cache stores the parsed
 * program rather than raw bytecode: Bloom-X builds its JIT runners at compile
 * time, and skipping the compiler would silently drop them.
 *
 * File format (little-endian):
 *   "BXBX"  u32 format_version
 *   u32 signature_len, signature bytes  (compiler version + build switches)
 *   u64 source_len, u64 source_hash     (FNV-1a 64 of the source bytes)
 *   u64 payload_len, u64 payload_hash   (FNV-1a 64 of the payload)
 *   payload: serialized AST (see bxcache.c)
 *
 * Any mismatch, truncation or corruption is a cache miss: the caller parses
 * and compiles the source normally and rewrites the entry.  Cache I/O failures
 * are silent (never fatal, never longjmp).
 *
 * Location: $BLOOMX_CACHE_DIR, else $XDG_CACHE_HOME/bloomx, else
 * $HOME/.cache/bloomx.  Disable with BLOOMX_NO_CACHE=1 or --no-cache.
 * BLOOMX_CACHE_DEBUG=1 prints hit/miss lines to stderr.
 */
#ifndef BLOOMX_BXCACHE_H
#define BLOOMX_BXCACHE_H

#include <stddef.h>
#include "parser.h"

/* Runtime on/off switch (--no-cache).  The BLOOMX_NO_CACHE environment
   variable also disables the cache; both are checked by bxcache_enabled(). */
void bxcache_set_enabled(int on);
int  bxcache_enabled(void);

/* Build the cache file path for `identity` (canonical source path).
   Returns 1 and writes a NUL-terminated path, or 0 when caching is disabled
   or no cache directory is configured. */
int bxcache_path_for(const char *identity, char *out, size_t out_size);

/* Return the cached AST for `source` when the entry for `identity` is valid
   for exactly these source bytes; NULL on any miss or error. */
ASTNode *bxcache_load(const char *identity, const char *source, size_t source_len);

/* Save `ast` for `source` under `identity` (atomic temp file + rename).
   Returns 1 on success, 0 when skipped or on any I/O error. */
int bxcache_save(const char *identity, const char *source, size_t source_len,
                 const ASTNode *ast);

#endif /* BLOOMX_BXCACHE_H */
