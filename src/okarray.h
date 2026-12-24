#ifndef OK_ARRAY_H
#define OK_ARRAY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h> // for memcpy

#include "okmm.h"

#define ARRAY_DEFAULT_TYPE_DEINIT(t, userdata)

#define ARRAY_DECLARE(name, type)                                                                                      \
  typedef struct name name;                                                                                            \
  struct name {                                                                                                        \
    type* data;                                                                                                        \
    size_t count;                                                                                                      \
    size_t capacity;                                                                                                   \
    size_t max_elements;                                                                                               \
    allocators* alloc;                                                                                                 \
    void* userdata;                                                                                                    \
  };                                                                                                                   \
                                                                                                                       \
  void name##_init(name* p_array, allocators* p_alloc, void* p_userdata);                                              \
  void name##_deinit(name* p_array);                                                                                   \
  void name##_free_storage(name* p_array);                                                                             \
  bool name##_grow(name* p_array, const size_t p_new_capacity);                               /* false: oom */         \
  bool name##_append(name* p_array, type p_element);                                          /* false: oom */         \
  bool name##_append_n(name* p_array, const type* p_elements, const size_t p_elements_count); /* false: oom */         \
                                                                                                                       \
  /* [p_first, p_last) */                                                                                              \
  bool name##_remove(name* p_array, const size_t p_first, const size_t p_last); /* false: out of range */              \
  bool name##_pop(name* p_array);                                               /* flase: oom */                       \
  bool name##_insert(name* p_array,                                                                                    \
                     const size_t p_at,                                                                                \
                     const type* p_elements,                                                                           \
                     const size_t p_elements_count);      /* false: out of range or oom */                             \
  bool name##_ensure(name* p_array, const size_t p_size); /* false: oom */

#define ARRAY_DEFINE(name, type, deinit)                                                                               \
  void name##_init(name* p_array, allocators* p_alloc, void* p_userdata) {                                             \
    p_array->count = 0;                                                                                                \
    p_array->capacity = 0;                                                                                             \
    p_array->data = NULL;                                                                                              \
    p_array->alloc = p_alloc;                                                                                          \
    p_array->userdata = p_userdata;                                                                                    \
    p_array->max_elements = SIZE_MAX / sizeof(type);                                                                   \
  }                                                                                                                    \
                                                                                                                       \
  void name##_deinit(name* p_array) {                                                                                  \
    for (size_t i = 0; i < p_array->count; ++i) {                                                                      \
      deinit(&p_array->data[i], p_array->userdata);                                                                    \
    }                                                                                                                  \
    name##_free_storage(p_array);                                                                                      \
  }                                                                                                                    \
                                                                                                                       \
  void name##_free_storage(name* p_array) {                                                                            \
    if (p_array->data != NULL) {                                                                                       \
      p_array->alloc->reallocate(p_array->alloc, p_array->data, sizeof(type) * p_array->capacity, 0);                  \
    }                                                                                                                  \
    name##_init(p_array, p_array->alloc, p_array->userdata);                                                           \
  }                                                                                                                    \
                                                                                                                       \
  bool name##_grow(name* p_array, const size_t p_new_capacity) {                                                       \
    if (p_new_capacity > p_array->max_elements || p_new_capacity < p_array->count) {                                   \
      return false;                                                                                                    \
    }                                                                                                                  \
    if (p_new_capacity == p_array->capacity) {                                                                         \
      return true;                                                                                                     \
    }                                                                                                                  \
    type* ptr = (type*)p_array->alloc->reallocate(                                                                     \
        p_array->alloc, p_array->data, sizeof(type) * p_array->capacity, sizeof(type) * p_new_capacity);               \
    if (ptr == NULL) {                                                                                                 \
      return false;                                                                                                    \
    }                                                                                                                  \
    p_array->data = ptr;                                                                                               \
    p_array->capacity = p_new_capacity;                                                                                \
    return true;                                                                                                       \
  }                                                                                                                    \
                                                                                                                       \
  bool name##_ensure(name* p_array, const size_t p_min_capacity) {                                                     \
    if (p_min_capacity <= p_array->capacity) {                                                                         \
      return true;                                                                                                     \
    }                                                                                                                  \
    const size_t new_cap = array_calc_grow_capacity(p_array->capacity, p_min_capacity, p_array->max_elements);         \
    return new_cap != 0 && name##_grow(p_array, new_cap);                                                              \
  }                                                                                                                    \
                                                                                                                       \
  bool name##_append(name* p_array, type p_element) {                                                                  \
    if (p_array->count >= p_array->max_elements) {                                                                     \
      return false;                                                                                                    \
    }                                                                                                                  \
    if (!name##_ensure(p_array, p_array->count + 1)) {                                                                 \
      return false;                                                                                                    \
    }                                                                                                                  \
    p_array->data[p_array->count++] = p_element;                                                                       \
    return true;                                                                                                       \
  }                                                                                                                    \
                                                                                                                       \
  bool name##_append_n(name* p_array, const type* p_elements, const size_t p_elements_count) {                         \
    if (p_elements_count == 0) {                                                                                       \
      return true;                                                                                                     \
    }                                                                                                                  \
    if (p_elements == NULL || p_elements_count > p_array->max_elements - p_array->count) {                             \
      return false;                                                                                                    \
    }                                                                                                                  \
    if (!name##_ensure(p_array, p_array->count + p_elements_count)) {                                                  \
      return false;                                                                                                    \
    }                                                                                                                  \
    memcpy(p_array->data + p_array->count, p_elements, sizeof(type) * p_elements_count);                               \
    p_array->count += p_elements_count;                                                                                \
    return true;                                                                                                       \
  }                                                                                                                    \
                                                                                                                       \
  bool name##_remove(name* p_array, const size_t p_first, const size_t p_last) {                                       \
    if (p_first > p_last || p_last > p_array->count) {                                                                 \
      return false;                                                                                                    \
    }                                                                                                                  \
    for (size_t i = p_first; i < p_last; ++i) {                                                                        \
      deinit(&p_array->data[i], p_array->userdata);                                                                    \
    }                                                                                                                  \
    const size_t rmcount = p_last - p_first;                                                                           \
    const size_t diff = p_array->count - p_last;                                                                       \
    if (diff > 0) {                                                                                                    \
      memmove(p_array->data + p_first, p_array->data + p_last, sizeof(type) * diff);                                   \
    }                                                                                                                  \
    p_array->count -= rmcount;                                                                                         \
    return true;                                                                                                       \
  }                                                                                                                    \
                                                                                                                       \
  bool name##_pop(name* p_array) {                                                                                     \
    if (p_array->count <= 0) {                                                                                         \
      return false;                                                                                                    \
    }                                                                                                                  \
    p_array->count--;                                                                                                  \
    deinit(&p_array->data[p_array->count], p_array->userdata);                                                         \
    return true;                                                                                                       \
  }                                                                                                                    \
                                                                                                                       \
  bool name##_insert(name* p_array, const size_t p_at, const type* p_elements, const size_t p_elements_count) {        \
    if (p_at > p_array->count) {                                                                                       \
      return false;                                                                                                    \
    }                                                                                                                  \
    if (p_elements_count == 0) {                                                                                       \
      return true;                                                                                                     \
    }                                                                                                                  \
    if (p_elements == NULL || p_elements_count > p_array->max_elements - p_array->count) {                             \
      return false;                                                                                                    \
    }                                                                                                                  \
    if (!name##_ensure(p_array, p_elements_count + p_array->count)) {                                                  \
      return false;                                                                                                    \
    }                                                                                                                  \
    if (p_at != p_array->count) {                                                                                      \
      memmove(p_array->data + p_at + p_elements_count,                                                                 \
              p_array->data + p_at,                                                                                    \
              sizeof(type) * (size_t)(p_array->count - p_at));                                                         \
    }                                                                                                                  \
    memcpy(p_array->data + p_at, p_elements, sizeof(type) * (size_t)p_elements_count);                                 \
    p_array->count += p_elements_count;                                                                                \
    return true;                                                                                                       \
  }

static inline size_t array_calc_grow_capacity(size_t p_capacity, size_t p_needed, size_t p_max_elements) {
  if (p_needed > p_max_elements) {
    return 0;
  }
  size_t doubled = p_capacity < 8 ? 8 : (p_capacity > p_max_elements / 2 ? p_max_elements : p_capacity * 2);
  return doubled >= p_needed ? doubled : p_needed;
}

#endif // OK_ARRAY_H
