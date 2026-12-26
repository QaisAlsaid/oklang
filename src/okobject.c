#include <stdio.h>
#include <stdlib.h>

#include "okobject.h"
#include "okobject_store.h"

static void object_init(object* p_object, uint32_t p_type) {
  p_object->info = p_type & 0x00ffffff;
  p_object->next = NULL;
}

static void object_deinit(object* p_object) {
  (void)p_object;
}

uint32_t object_get_type(object* p_object) {
  return p_object->info & 0x00ffffff;
}

typedef enum {
  OBJECT_FLAG_MARKED = 0,
} object_flags;

bool object_is_marked(object* p_object) {
  return (p_object->info & (UINT32_C(1) << (24 + OBJECT_FLAG_MARKED))) != 0;
}

void object_set_marked(object* p_object, bool p_marked) {
  const uint32_t mask = UINT32_C(1) << (24 + OBJECT_FLAG_MARKED);
  p_object->info = p_marked ? p_object->info | mask : p_object->info & ~mask;
}

static bool object_string_init(object_string* p_object_string, const ok_string_view p_string, object_specs* p_specs) {
  object_init(&p_object_string->object, OBJ_STRING);
  p_object_string->string = create_string_from_string_view(p_string, p_specs->alloc);
  return p_object_string->string.chars != NULL && p_string.info != 0;
}

static void object_string_deinit(object_string* p_object_string, object_specs* p_specs) {
  string_deinit(&p_object_string->string, p_specs->alloc);
  object_deinit(&p_object_string->object);
}

object_string* create_object_string(const ok_string_view p_string, object_specs* p_specs) {
  object_string* object_str = (object_string*)p_specs->alloc->allocate(p_specs->alloc, sizeof(object_string));
  if (object_str == NULL) {
    return NULL;
  }
  if (!object_string_init(object_str, p_string, p_specs)) {
    p_specs->alloc->release(p_specs->alloc, object_str);
    return NULL;
  }
  object_store_append(p_specs->store, (object*)object_str);
  return object_str;
}

static void object_function_init(object_function* p_object_function,
                                 object_string* p_name,
                                 uint16_t p_arity,
                                 object_specs* p_specs) {
  object_init(&p_object_function->object, OBJ_FUNCTION);
  p_object_function->name = p_name;
  p_object_function->arity = p_arity;
  p_object_function->registers = 0;
  upvalue_descriptor_array_init(&p_object_function->upvalues, p_specs->alloc, NULL);
  chunk_init(&p_object_function->chunk, p_specs->alloc);
}

static void object_function_deinit(object_function* p_object_function, object_specs* p_specs) {
  (void)p_specs;
  chunk_deinit(&p_object_function->chunk);
  upvalue_descriptor_array_deinit(&p_object_function->upvalues);
  p_object_function->arity = 0;
  p_object_function->name = NULL;
  object_deinit(&p_object_function->object);
}

object_function* create_object_function(object_string* p_name, uint16_t p_arity, object_specs* p_specs) {
  object_function* object_fu = (object_function*)p_specs->alloc->allocate(p_specs->alloc, sizeof(object_function));
  if (object_fu == NULL) {
    return NULL;
  }
  object_function_init(object_fu, p_name, p_arity, p_specs);
  object_store_append(p_specs->store, (object*)object_fu);
  return object_fu;
}

ARRAY_DEFINE(upvalue_array, object_upvalue*, ARRAY_DEFAULT_TYPE_DEINIT)
ARRAY_DEFINE(upvalue_descriptor_array, upvalue_descriptor, ARRAY_DEFAULT_TYPE_DEINIT)

static bool object_closure_init(object_closure* p_closure, object_function* p_function, object_specs* p_specs) {
  object_init(&p_closure->object, OBJ_CLOSURE);
  p_closure->function = p_function;
  upvalue_array_init(&p_closure->upvalues, p_specs->alloc, NULL);
  return upvalue_array_grow(&p_closure->upvalues, p_function->upvalues.count);
}

static void object_closure_deinit(object_closure* p_closure, object_specs* p_specs) {
  (void)p_specs;
  upvalue_array_deinit(&p_closure->upvalues);
  p_closure->function = NULL;
  object_deinit(&p_closure->object);
}

object_closure* create_object_closure(object_function* p_function, object_specs* p_specs) {
  object_closure* closure = (object_closure*)p_specs->alloc->allocate(p_specs->alloc, sizeof(object_closure));
  if (closure == NULL) {
    return NULL;
  }
  if (!object_closure_init(closure, p_function, p_specs)) {
    p_specs->alloc->release(p_specs->alloc, closure);
    return NULL;
  }
  object_store_append(p_specs->store, (object*)closure);
  return closure;
}

static void object_upvalue_init(object_upvalue* p_object_upvalue, uint32_t p_location, object_specs* p_specs) {
  (void)p_specs;
  object_init(&p_object_upvalue->object, OBJ_UPVALUE);
  p_object_upvalue->info = p_location & 0x00ffffff;
  p_object_upvalue->next = NULL;
  p_object_upvalue->closed = NULL_AS_VALUE();
}

static void object_upvalue_deinit(object_upvalue* p_object_upvalue, object_specs* p_specs) {
  (void)p_specs;
  p_object_upvalue->closed = NULL_AS_VALUE();
  p_object_upvalue->next = NULL;
  p_object_upvalue->info = 0;
  object_deinit(&p_object_upvalue->object);
}

void object_upvalue_set_location(object_upvalue* p_upvalue, uint32_t p_location) {
  p_upvalue->info = (p_upvalue->info & 0xff000000) | (p_location & 0x00ffffff);
}

void object_upvalue_set_closed(object_upvalue* p_upvalue) {
  p_upvalue->info |= UINT32_C(1) << 24;
}

uint32_t object_upvalue_get_location(object_upvalue* p_upvalue) {
  return p_upvalue->info & 0x00ffffff;
}

bool object_upvalue_is_closed(object_upvalue* p_upvalue) {
  return (p_upvalue->info & (UINT32_C(1) << 24)) != 0;
}

value* object_upvalue_get_value(object_upvalue* p_upvalue, value* p_frame_window) {
  if (object_upvalue_is_closed(p_upvalue)) {
    return &p_upvalue->closed;
  }
  return &p_frame_window[object_upvalue_get_location(p_upvalue)];
}

object_upvalue* create_object_upvalue(uint32_t p_location, object_specs* p_specs) {
  object_upvalue* object_up = (object_upvalue*)p_specs->alloc->allocate(p_specs->alloc, sizeof(object_upvalue));
  if (object_up == NULL) {
    return NULL;
  }
  object_upvalue_init(object_up, p_location, p_specs);
  object_store_append(p_specs->store, (object*)object_up);
  return object_up;
}

void object_native_value_init(object_native_value* p_native_value,
                              void* p_user_data,
                              ok_native_destructor p_destructor,
                              ok_native_tracer p_tracer,
                              object_specs* p_specs) {
  (void)p_specs;
  object_init(&p_native_value->object, OBJ_NATIVE_VALUE);
  p_native_value->user_data = p_user_data;
  p_native_value->destructor = p_destructor;
  p_native_value->tracer = p_tracer;
}

void object_native_value_deinit(object_native_value* p_native_value, object_specs* p_specs) {
  (void)p_specs;
  if (p_native_value->destructor) {
    p_native_value->destructor(p_native_value->user_data);
  }
  p_native_value->user_data = NULL;
  object_deinit(&p_native_value->object);
}
object_native_value* create_object_native_value(void* p_user_data,
                                                ok_native_destructor p_destructor,
                                                ok_native_tracer p_tracer,
                                                object_specs* p_specs) {
  object_native_value* native_value =
      (object_native_value*)p_specs->alloc->allocate(p_specs->alloc, sizeof(object_native_value));
  if (native_value == NULL) {
    return NULL;
  }
  object_native_value_init(native_value, p_user_data, p_destructor, p_tracer, p_specs);
  object_store_append(p_specs->store, (object*)native_value);
  return native_value;
}

void object_native_function_init(object_native_function* p_native_function,
                                 ok_string_view p_name,
                                 uint16_t p_arity,
                                 ok_native_fn p_cb,
                                 object_specs* p_specs) {
  object_init(&p_native_function->object, OBJ_NATIVE_FUNCTION);
  p_native_function->name = create_string_from_string_view(p_name, p_specs->alloc);
  p_native_function->arity = p_arity;
  p_native_function->function = p_cb;
}

void object_native_function_deinit(object_native_function* p_native_function, object_specs* p_specs) {
  string_deinit(&p_native_function->name, p_specs->alloc);
  p_native_function->arity = 0;
  p_native_function->function = NULL;
  object_deinit(&p_native_function->object);
}

object_native_function*
create_object_native_function(ok_string_view p_name, uint16_t p_arity, ok_native_fn p_cb, object_specs* p_specs) {
  object_native_function* native_function =
      (object_native_function*)p_specs->alloc->allocate(p_specs->alloc, sizeof(object_native_function));
  if (native_function == NULL) {
    return NULL;
  }
  object_native_function_init(native_function, p_name, p_arity, p_cb, p_specs);
  object_store_append(p_specs->store, (object*)native_function);
  return native_function;
}

bool object_array_init(object_array* p_array, const value* p_values, const uint32_t p_count, object_specs* p_specs) {
  object_init(&p_array->object, OBJ_ARRAY);
  value_array_init(&p_array->array, p_specs->alloc, NULL);
  if (!value_array_append_n(&p_array->array, p_values, p_count)) {
    return false;
  }
  return true;
}

void object_array_deinit(object_array* p_array, object_specs* p_specs) {
  (void)p_specs;
  value_array_deinit(&p_array->array);
  object_deinit(&p_array->object);
}

object_array* create_object_array(const value* p_values, const uint32_t p_count, object_specs* p_specs) {
  object_array* arr = p_specs->alloc->allocate(p_specs->alloc, sizeof(object_array));
  if (!object_array_init(arr, p_values, p_count, p_specs)) {
    p_specs->alloc->release(p_specs->alloc, arr);
    return NULL;
  }
  object_store_append(p_specs->store, (object*)arr);
  return arr;
}

void object_dispatch_deinit(object* p_object, object_specs* p_specs) {
  switch (object_get_type(p_object)) {
  case OBJ_STRING:
    object_string_deinit((object_string*)p_object, p_specs);
    break;
  case OBJ_FUNCTION:
    object_function_deinit((object_function*)p_object, p_specs);
    break;
  case OBJ_CLOSURE:
    object_closure_deinit((object_closure*)p_object, p_specs);
    break;
  case OBJ_UPVALUE:
    object_upvalue_deinit((object_upvalue*)p_object, p_specs);
    break;
  case OBJ_NATIVE_VALUE:
    object_native_value_deinit((object_native_value*)p_object, p_specs);
    break;
  case OBJ_NATIVE_FUNCTION:
    object_native_function_deinit((object_native_function*)p_object, p_specs);
    break;
  case OBJ_ARRAY:
    object_array_deinit((object_array*)p_object, p_specs);
    break;
  }
}

void objects_list_deinit(object* p_head, object_specs* p_specs) {
  while (p_head != NULL) {
    object* temp = p_head->next; // copy now since object_deinit nullifies the next pointer.
    object_dispatch_deinit(p_head, p_specs);
    p_specs->alloc->release(p_specs->alloc, p_head);
    p_head = temp;
  }
}

void object_debug_print(object* p_object) {
  switch (object_get_type(p_object)) {
  case OBJ_STRING: {
    printf("%s", ((object_string*)p_object)->string.chars);
    break;
  }
  case OBJ_FUNCTION: {
    object_function* fu = (object_function*)p_object;
    printf("<fu %s a: %d>", fu->name->string.chars, fu->arity);
    break;
  }
  case OBJ_CLOSURE: {
    object_closure* closure = (object_closure*)p_object;
    printf("<closure %s a: %d u: %zu>",
           closure->function->name->string.chars,
           closure->function->arity,
           closure->function->upvalues.count);
    break;
  }
  case OBJ_UPVALUE: {
    printf("<upvalue %p>", (void*)p_object);
    break;
  }
  case OBJ_NATIVE_VALUE: {
    printf("<native value %p>", ((object_native_value*)p_object)->user_data);
    break;
  }
  case OBJ_NATIVE_FUNCTION: {
    object_native_function* fu = (object_native_function*)p_object;
    printf("<native function %s a: %d %p>", fu->name.chars, fu->arity, (void*)(uintptr_t)fu->function);
    break;
  }
  case OBJ_ARRAY: {
    object_array* arr = (object_array*)p_object;
    printf("<array %p l: %zu>", (void*)p_object, arr->array.count);
    break;
  }
  }
}
