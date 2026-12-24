#ifndef OK_MAP_H
#define OK_MAP_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "okmm.h"

#define MAP_DECLARE(name, key_type, value_type, probe_type, hash_type)                                                 \
  typedef struct name name;                                                                                            \
  struct name {                                                                                                        \
    size_t count;                                                                                                      \
    size_t capacity;                                                                                                   \
    size_t max_elements;                                                                                               \
    key_type* keys;                                                                                                    \
    value_type* values;                                                                                                \
    hash_type* hashes;                                                                                                 \
    allocators* alloc;                                                                                                 \
    void* userdata;                                                                                                    \
  };                                                                                                                   \
  void name##_init(name* p_map, allocators* p_alloc, void* p_userdata);                                                \
  void name##_deinit(name* p_map);                                                                                     \
  value_type* name##_get(name* p_map, probe_type p_probe);              /* NULL: not found */                          \
  bool name##_set(name* p_map, probe_type p_probe, value_type p_value); /* false: oom */                               \
  bool name##_remove(name* p_map, probe_type p_probe);                  /* false: not found */

// best api ever, so nice and easy to use >_<
#define MAP_DEFINE(name,                                                                                               \
                   key_type,                                                                                           \
                   value_type,                                                                                         \
                   probe_type,                                                                                         \
                   hash_type,                                                                                          \
                   is_key_empty,                                                                                       \
                   key_set_empty,                                                                                      \
                   key_clone,                                                                                          \
                   key_deinit,                                                                                         \
                   value_deinit,                                                                                       \
                   probe_hash,                                                                                         \
                   probe_matches)                                                                                      \
  void name##_init(name* p_map, allocators* p_alloc, void* p_userdata) {                                               \
    p_map->alloc = p_alloc;                                                                                            \
    p_map->count = 0;                                                                                                  \
    p_map->capacity = 0;                                                                                               \
    p_map->keys = NULL;                                                                                                \
    p_map->values = NULL;                                                                                              \
    p_map->hashes = NULL;                                                                                              \
    p_map->userdata = p_userdata;                                                                                      \
    size_t largest = sizeof(value_type) > sizeof(key_type) ? sizeof(value_type) : sizeof(key_type);                    \
    largest = largest > sizeof(hash_type) ? largest : sizeof(hash_type);                                               \
    p_map->max_elements = SIZE_MAX / largest;                                                                          \
  }                                                                                                                    \
                                                                                                                       \
  void name##_deinit(name* p_map) {                                                                                    \
    if (p_map->keys != NULL) {                                                                                         \
      for (size_t i = 0; i < p_map->capacity; ++i) {                                                                   \
        if (!is_key_empty(p_map->keys[i], p_map->userdata)) {                                                          \
          key_deinit(&p_map->keys[i], p_map->userdata);                                                                \
          value_deinit(&p_map->values[i], p_map->userdata);                                                            \
        }                                                                                                              \
      }                                                                                                                \
      p_map->alloc->release(p_map->alloc, p_map->keys);                                                                \
      p_map->alloc->release(p_map->alloc, p_map->values);                                                              \
      p_map->alloc->release(p_map->alloc, p_map->hashes);                                                              \
    }                                                                                                                  \
    p_map->keys = NULL;                                                                                                \
    p_map->values = NULL;                                                                                              \
    p_map->hashes = NULL;                                                                                              \
    p_map->capacity = 0;                                                                                               \
    p_map->count = 0;                                                                                                  \
  }                                                                                                                    \
                                                                                                                       \
  static bool name##_find_slot(const name* p_map, size_t* p_slot, hash_type p_hash, probe_type p_probe) {              \
    if (p_map->capacity == 0) {                                                                                        \
      return false;                                                                                                    \
    }                                                                                                                  \
    const size_t mask = p_map->capacity - 1;                                                                           \
    size_t i = (size_t)p_hash & mask;                                                                                  \
    while (!is_key_empty(p_map->keys[i], p_map->userdata)) {                                                           \
      if (p_map->hashes[i] == p_hash && probe_matches(p_probe, p_map->keys[i], p_map->userdata)) {                     \
        *p_slot = i;                                                                                                   \
        return true;                                                                                                   \
      }                                                                                                                \
      i = (i + 1) & mask;                                                                                              \
    }                                                                                                                  \
    return false;                                                                                                      \
  }                                                                                                                    \
                                                                                                                       \
  static bool name##_grow(name* p_map) {                                                                               \
    const size_t new_capacity =                                                                                        \
        p_map->capacity == 0 ? 8 : (p_map->capacity > p_map->max_elements / 2 ? 0 : p_map->capacity * 2);              \
    if (new_capacity == 0) {                                                                                           \
      return false;                                                                                                    \
    }                                                                                                                  \
    key_type* new_keys = (key_type*)p_map->alloc->allocate(p_map->alloc, new_capacity * sizeof(key_type));             \
    if (new_keys == NULL) {                                                                                            \
      return false;                                                                                                    \
    }                                                                                                                  \
    value_type* new_values = (value_type*)p_map->alloc->allocate(p_map->alloc, new_capacity * sizeof(value_type));     \
    if (new_values == NULL) {                                                                                          \
      p_map->alloc->release(p_map->alloc, new_keys);                                                                   \
      return false;                                                                                                    \
    }                                                                                                                  \
    hash_type* new_hashes = (hash_type*)p_map->alloc->allocate(p_map->alloc, new_capacity * sizeof(hash_type));        \
    if (new_hashes == NULL) {                                                                                          \
      p_map->alloc->release(p_map->alloc, new_keys);                                                                   \
      p_map->alloc->release(p_map->alloc, new_values);                                                                 \
      return false;                                                                                                    \
    }                                                                                                                  \
    for (size_t i = 0; i < new_capacity; ++i) {                                                                        \
      key_set_empty(&new_keys[i], p_map->userdata);                                                                    \
    }                                                                                                                  \
    for (size_t i = 0; i < p_map->capacity; ++i) {                                                                     \
      if (is_key_empty(p_map->keys[i], p_map->userdata)) {                                                             \
        continue;                                                                                                      \
      }                                                                                                                \
      size_t j = (size_t)p_map->hashes[i] & (new_capacity - 1);                                                        \
      while (!is_key_empty(new_keys[j], p_map->userdata)) {                                                            \
        j = (j + 1) & (new_capacity - 1);                                                                              \
      }                                                                                                                \
      new_keys[j] = p_map->keys[i];                                                                                    \
      new_values[j] = p_map->values[i];                                                                                \
      new_hashes[j] = p_map->hashes[i];                                                                                \
    }                                                                                                                  \
    p_map->alloc->release(p_map->alloc, p_map->keys);                                                                  \
    p_map->alloc->release(p_map->alloc, p_map->values);                                                                \
    p_map->alloc->release(p_map->alloc, p_map->hashes);                                                                \
    p_map->keys = new_keys;                                                                                            \
    p_map->values = new_values;                                                                                        \
    p_map->hashes = new_hashes;                                                                                        \
    p_map->capacity = new_capacity;                                                                                    \
    return true;                                                                                                       \
  }                                                                                                                    \
                                                                                                                       \
  value_type* name##_get(name* p_map, probe_type p_probe) {                                                            \
    size_t slot = 0;                                                                                                   \
    if (name##_find_slot(p_map, &slot, probe_hash(p_probe, p_map->userdata), p_probe)) {                               \
      return &p_map->values[slot];                                                                                     \
    }                                                                                                                  \
    return NULL;                                                                                                       \
  }                                                                                                                    \
                                                                                                                       \
  bool name##_set(name* p_map, probe_type p_probe, value_type p_value) {                                               \
    const hash_type hash = probe_hash(p_probe, p_map->userdata);                                                       \
    size_t slot = 0;                                                                                                   \
    if (name##_find_slot(p_map, &slot, hash, p_probe)) {                                                               \
      value_deinit(&p_map->values[slot], p_map->userdata);                                                             \
      p_map->values[slot] = p_value;                                                                                   \
      return true;                                                                                                     \
    }                                                                                                                  \
    /* 75% load factor, handles zero capacity (requires growth to be N^2 which is the case) */                         \
    if (p_map->count >= p_map->capacity - (p_map->capacity >> 2)) {                                                    \
      if (!name##_grow(p_map)) {                                                                                       \
        return false;                                                                                                  \
      }                                                                                                                \
    }                                                                                                                  \
    const size_t mask = p_map->capacity - 1;                                                                           \
    size_t i = (size_t)hash & mask;                                                                                    \
    while (!is_key_empty(p_map->keys[i], p_map->userdata)) {                                                           \
      i = (i + 1) & mask;                                                                                              \
    }                                                                                                                  \
    key_type new_key = key_clone(p_probe, p_map->userdata);                                                            \
    if (is_key_empty(new_key, p_map->userdata)) {                                                                      \
      return false;                                                                                                    \
    }                                                                                                                  \
    p_map->keys[i] = new_key;                                                                                          \
    p_map->hashes[i] = hash;                                                                                           \
    p_map->values[i] = p_value;                                                                                        \
    p_map->count++;                                                                                                    \
    return true;                                                                                                       \
  }                                                                                                                    \
                                                                                                                       \
  bool name##_remove(name* p_map, probe_type p_probe) {                                                                \
    const hash_type hash = probe_hash(p_probe, p_map->userdata);                                                       \
    size_t slot = 0;                                                                                                   \
    if (!name##_find_slot(p_map, &slot, hash, p_probe)) {                                                              \
      return false;                                                                                                    \
    }                                                                                                                  \
    key_deinit(&p_map->keys[slot], p_map->userdata);                                                                   \
    value_deinit(&p_map->values[slot], p_map->userdata);                                                               \
    const size_t mask = p_map->capacity - 1;                                                                           \
    size_t gap = slot;                                                                                                 \
    for (;;) {                                                                                                         \
      key_set_empty(&p_map->keys[gap], p_map->userdata);                                                               \
      size_t k = gap;                                                                                                  \
      for (;;) {                                                                                                       \
        k = (k + 1) & mask;                                                                                            \
        if (is_key_empty(p_map->keys[k], p_map->userdata)) {                                                           \
          p_map->count--;                                                                                              \
          return true;                                                                                                 \
        }                                                                                                              \
        const size_t prefered = (size_t)p_map->hashes[k] & mask;                                                       \
        /* k fills the gap only when its prefered place is at or before the gap, i.e. the distance from prefered to k  \
         * should be larger or equal to the distance from gap to k. otherwise we keep walking */                       \
        if (((k - prefered) & mask) >= ((k - gap) & mask)) {                                                           \
          break;                                                                                                       \
        }                                                                                                              \
      }                                                                                                                \
      p_map->keys[gap] = p_map->keys[k];                                                                               \
      p_map->values[gap] = p_map->values[k];                                                                           \
      p_map->hashes[gap] = p_map->hashes[k];                                                                           \
      gap = k;                                                                                                         \
    }                                                                                                                  \
  }

#endif // OK_MAP_H
