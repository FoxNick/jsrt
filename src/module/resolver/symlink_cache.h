#ifndef __JSRT_MODULE_SYMLINK_CACHE_H__
#define __JSRT_MODULE_SYMLINK_CACHE_H__

/**
 * @file symlink_cache.h
 * @brief Cache for symlink-resolved module paths.
 *
 * jsrt_resolve_symlink() calls realpath(), which walks every path component
 * and issues a syscall per level. On the embedded/proot filesystems a single
 * realpath() call measured ~395us, and the module loader performs it on
 * every require() even when the module is already cached. Caching the
 * resolved path removes that cost from the repeated-require path.
 *
 * The cache is per module loader (per runtime), so it never crosses runtime
 * boundaries.
 */

#include <stdbool.h>

typedef struct JSRT_SymlinkCache JSRT_SymlinkCache;

/**
 * Create an empty symlink resolution cache.
 * @return New cache or NULL on allocation failure.
 */
JSRT_SymlinkCache* jsrt_symlink_cache_create(void);

/**
 * Free the cache and every cached path.
 */
void jsrt_symlink_cache_free(JSRT_SymlinkCache* cache);

/**
 * Look up a previously resolved path.
 * @param cache Cache to query (may be NULL)
 * @param path Original path
 * @param resolved_out Receives the cached resolved path (borrowed, do not free)
 * @return true when the path was found in the cache
 */
bool jsrt_symlink_cache_get(JSRT_SymlinkCache* cache, const char* path, const char** resolved_out);

/**
 * Store a resolved path.
 * @param cache Cache to update (may be NULL)
 * @param path Original path
 * @param resolved Resolved path (copied)
 */
void jsrt_symlink_cache_put(JSRT_SymlinkCache* cache, const char* path, const char* resolved);

#endif /* __JSRT_MODULE_SYMLINK_CACHE_H__ */
