#include "symlink_cache.h"

#include <stdlib.h>
#include <string.h>

/* Open-addressed hash table with a small linear-probe window. The number of
 * distinct module paths per process is small (tens to hundreds), so a fixed
 * power-of-two table that grows on demand keeps the lookup cheap without the
 * per-entry node allocation a chained map would need. */

#define SYMLINK_CACHE_INITIAL_CAPACITY 64
#define SYMLINK_CACHE_MAX_ENTRIES 4096

typedef struct {
  char* path;      /* original path (owned) */
  char* resolved;  /* resolved path (owned) */
  bool occupied;
} JSRT_SymlinkCacheSlot;

struct JSRT_SymlinkCache {
  JSRT_SymlinkCacheSlot* slots;
  size_t capacity;  /* power of two */
  size_t size;      /* occupied slots */
};

static uint64_t symlink_cache_hash(const char* key) {
  /* FNV-1a */
  uint64_t hash = 14695981039346656037ULL;
  for (const unsigned char* p = (const unsigned char*)key; *p; p++) {
    hash ^= *p;
    hash *= 1099511628211ULL;
  }
  return hash;
}

JSRT_SymlinkCache* jsrt_symlink_cache_create(void) {
  JSRT_SymlinkCache* cache = (JSRT_SymlinkCache*)calloc(1, sizeof(JSRT_SymlinkCache));
  if (!cache)
    return NULL;
  cache->capacity = SYMLINK_CACHE_INITIAL_CAPACITY;
  cache->slots = (JSRT_SymlinkCacheSlot*)calloc(cache->capacity, sizeof(JSRT_SymlinkCacheSlot));
  if (!cache->slots) {
    free(cache);
    return NULL;
  }
  return cache;
}

void jsrt_symlink_cache_free(JSRT_SymlinkCache* cache) {
  if (!cache)
    return;
  if (cache->slots) {
    for (size_t i = 0; i < cache->capacity; i++) {
      if (cache->slots[i].occupied) {
        free(cache->slots[i].path);
        free(cache->slots[i].resolved);
      }
    }
    free(cache->slots);
  }
  free(cache);
}

/* Find the slot holding `path`, or the first free slot for insertion. */
static JSRT_SymlinkCacheSlot* symlink_cache_find_slot(JSRT_SymlinkCache* cache, const char* path,
                                                      bool* found) {
  size_t mask = cache->capacity - 1;
  size_t index = (size_t)(symlink_cache_hash(path) & mask);
  for (size_t probe = 0; probe < cache->capacity; probe++) {
    JSRT_SymlinkCacheSlot* slot = &cache->slots[index];
    if (!slot->occupied) {
      *found = false;
      return slot;
    }
    if (strcmp(slot->path, path) == 0) {
      *found = true;
      return slot;
    }
    index = (index + 1) & mask;
  }
  *found = false;
  return NULL;
}

static bool symlink_cache_grow(JSRT_SymlinkCache* cache) {
  size_t new_capacity = cache->capacity * 2;
  if (new_capacity == 0)
    return false;

  JSRT_SymlinkCacheSlot* new_slots =
      (JSRT_SymlinkCacheSlot*)calloc(new_capacity, sizeof(JSRT_SymlinkCacheSlot));
  if (!new_slots)
    return false;

  /* Re-insert every occupied slot into the larger table. */
  size_t mask = new_capacity - 1;
  for (size_t i = 0; i < cache->capacity; i++) {
    if (!cache->slots[i].occupied)
      continue;
    size_t index = (size_t)(symlink_cache_hash(cache->slots[i].path) & mask);
    while (new_slots[index].occupied)
      index = (index + 1) & mask;
    new_slots[index] = cache->slots[i];
  }

  free(cache->slots);
  cache->slots = new_slots;
  cache->capacity = new_capacity;
  return true;
}

bool jsrt_symlink_cache_get(JSRT_SymlinkCache* cache, const char* path, const char** resolved_out) {
  if (!cache || !cache->slots || !path || !resolved_out)
    return false;

  bool found = false;
  JSRT_SymlinkCacheSlot* slot = symlink_cache_find_slot(cache, path, &found);
  if (!found || !slot)
    return false;

  *resolved_out = slot->resolved;
  return true;
}

void jsrt_symlink_cache_put(JSRT_SymlinkCache* cache, const char* path, const char* resolved) {
  if (!cache || !cache->slots || !path || !resolved)
    return;
  if (cache->size >= SYMLINK_CACHE_MAX_ENTRIES)
    return;

  /* Keep the load factor below 50% so probe sequences stay short. */
  if ((cache->size + 1) * 2 > cache->capacity) {
    if (!symlink_cache_grow(cache))
      return;
  }

  bool found = false;
  JSRT_SymlinkCacheSlot* slot = symlink_cache_find_slot(cache, path, &found);
  if (!slot)
    return;

  if (found) {
    /* Refresh the stored value (the file may have been re-linked). */
    char* copy = strdup(resolved);
    if (!copy)
      return;
    free(slot->resolved);
    slot->resolved = copy;
    return;
  }

  char* path_copy = strdup(path);
  char* resolved_copy = strdup(resolved);
  if (!path_copy || !resolved_copy) {
    free(path_copy);
    free(resolved_copy);
    return;
  }
  slot->path = path_copy;
  slot->resolved = resolved_copy;
  slot->occupied = true;
  cache->size++;
}
