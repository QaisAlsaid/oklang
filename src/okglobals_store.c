#include "okglobals_store.h"

#include "okutils.h"

#define ARE_KEYS_EQUAL(lhs, rhs)                                                                                       \
  (string_get_length(&lhs.string) == string_get_length(&rhs.string) &&                                                 \
   strncmp(lhs.string.chars, rhs.string.chars, string_get_length(&lhs.string)) == 0)
#define GET_HASH(key) (key.hash)

ARRAY_DEFINE(global_values, value, ARRAY_DEFAULT_TYPE_DEINIT)
ARRAY_DEFINE(global_descriptors, global, ARRAY_DEFAULT_TYPE_DEINIT)

#define GT_IS_KEY_EMPTY(key, userdata) ((key).chars == NULL)
#define GT_KEY_SET_EMPTY(key, userdata)                                                                                \
  do {                                                                                                                 \
    (key)->chars = NULL;                                                                                               \
    (key)->info = 0;                                                                                                   \
  } while (0)
#define GT_PROBE_HASH(probe, userdata) (default_hash_str(probe))
#define GT_PROBE_MATCHES(probe, key, userdata)                                                                         \
  (ok_string_view_get_length(&(probe)) == string_get_length(&(key)) &&                                                 \
   memcmp((key).chars, (probe).chars, ok_string_view_get_length(&(probe))) == 0)
#define GT_KEY_CLONE(probe, userdata) (create_string_from_string_view((probe), (allocators*)(userdata)))
#define GT_KEY_DEINIT(key, userdata) (string_deinit((key), (allocators*)(userdata)))
#define GT_VALUE_DEINIT(value, userdata)

MAP_DEFINE(globals_table,
           string,
           global_id,
           ok_string_view,
           hash_t,
           GT_IS_KEY_EMPTY,
           GT_KEY_SET_EMPTY,
           GT_KEY_CLONE,
           GT_KEY_DEINIT,
           GT_VALUE_DEINIT,
           GT_PROBE_HASH,
           GT_PROBE_MATCHES)

void globals_store_init(globals_store* p_globals, allocators* p_alloc) {
  p_globals->alloc = p_alloc;
  global_values_init(&p_globals->global_values, p_alloc, NULL);
  global_descriptors_init(&p_globals->global_descriptors, p_alloc, NULL);
  globals_table_init(&p_globals->table, p_alloc, p_alloc);
}

void globals_store_deinit(globals_store* p_globals) {
  globals_table_deinit(&p_globals->table);
  global_descriptors_deinit(&p_globals->global_descriptors);
  global_values_deinit(&p_globals->global_values);
}

global_id globals_store_add(globals_store* p_store, const ok_string_view p_identifier, global_flags p_flags) {
  global_id glob_id = {.index = 0, .errors = GLOBAL_OK, .flags = GLOBAL_FLAG_NONE};

  {
    global_id* glob = globals_table_get(&p_store->table, p_identifier);
    if (glob != NULL) {
      return *glob;
    }
  }

  if (p_store->global_values.count >= GLOBAL_MAX) {
    glob_id.errors = GLOBAL_OVERFLOW;
    return glob_id;
  }
  if (!global_values_append(&p_store->global_values, NULL_AS_VALUE())) {
    glob_id.errors = GLOBAL_ALLOCATION_FAILED;
    return glob_id;
  }
  // the value slot is the position just appended (count - 1): count was already incremented
  global global = {p_store->global_values.count - 1, p_flags, GLOBAL_OK};
  if (!global_descriptors_append(&p_store->global_descriptors, global)) {
    global_values_pop(&p_store->global_values);
    glob_id.errors = GLOBAL_ALLOCATION_FAILED;
    return glob_id;
  }
  glob_id.index = p_store->global_descriptors.count - 1;
  if (!globals_table_set(&p_store->table, p_identifier, glob_id)) {
    global_values_pop(&p_store->global_values);
    global_descriptors_pop(&p_store->global_descriptors);
    glob_id.errors = GLOBAL_ALLOCATION_FAILED;
    return glob_id;
  }
  return glob_id;
}

global_id globals_store_get(globals_store* p_store, const ok_string_view p_identifier) {
  {
    global_id* glob = globals_table_get(&p_store->table, p_identifier);
    if (glob != NULL) {
      return *glob;
    }
  }
  global_id glob = {.index = 0, .flags = GLOBAL_FLAG_NONE, .errors = GLOBAL_UNDEFINED};
  return glob;
}
