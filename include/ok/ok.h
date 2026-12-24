#ifndef OK_H
#define OK_H

#include <stdbool.h>

#include "ok/ok_fwd.h"
#include "ok/ok_source.h"
#include "ok/ok_specs.h"
#include "ok/ok_string.h"

#ifdef __cplusplus
extern "C" {
#endif // __cplusplus

typedef enum {
  OK,
  OK_PARSE_ERROR,
  OK_COMPILE_ERROR,
  OK_RUNTIME_ERROR,
} ok_result;

/* runtime */

// creates parser + compiler + vm, sets up pipline
ok* ok_create(ok_specs p_specs);
void ok_free(ok* p_ok);
// runs the pipline with the source.
// takes ownership of code and path strings.
ok_result ok_run(ok* p_ok, ok_source p_source);

/* values */

ok_value ok_value_null(void);
ok_value ok_value_bool(bool p_value);
ok_value ok_value_number(double p_value);
ok_value ok_value_user(uint64_t p_value);
ok_value ok_value_user_ptr(void* p_value);
ok_value ok_value_string(ok* p_ok, ok_string_view p_string);

bool ok_value_is_null(ok_value p_value);
bool ok_value_is_bool(ok_value p_value);
bool ok_value_is_number(ok_value p_value);
bool ok_value_is_user(ok_value p_value);
bool ok_value_is_object(ok_value p_value);
bool ok_value_is_string(ok_value p_value);
bool ok_value_is_function(ok_value p_value);
bool ok_value_is_native_function(ok_value p_value);
bool ok_value_is_native_value(ok_value p_value);

bool ok_value_as_bool(ok_value p_value);
double ok_value_as_number(ok_value p_value);
uint64_t ok_value_as_user(ok_value p_value);
void* ok_value_as_user_ptr(ok_value p_value);
ok_cstring_view ok_value_as_string(ok_value p_value);
void* ok_value_as_native_value(ok_value p_value);
ok_native_fn ok_value_as_native_function(ok_value p_value);

/* calls */
bool ok_call(ok* p_ok, ok_value p_callee, uint8_t p_argc, const ok_value* p_argv, ok_value* p_result);

/* globals */
bool ok_global_define(ok* p_ok, ok_string_view p_name, ok_value p_value, bool p_is_mutable);
bool ok_global_get(ok* p_ok, ok_string_view p_name, ok_value* p_value);

/* native */
bool ok_global_define_native_function(ok* p_ok, ok_string_view p_name, uint8_t p_arity, ok_native_fn p_cb);
bool ok_native_error(ok* p_ok, ok_string_view p_message);

// TODO: just like tracer find a way to make ok* reachable to the destructor
ok_value ok_native_value_new(ok* p_ok, void* p_userdata, ok_native_destructor p_destructor, ok_native_tracer p_tracer);

/* gc */

#define OK_REF_INVALID UINT32_MAX
#define OK_IS_REF_VALID(ref) (ref != OK_REF_INVALID)

void ok_gc_pause(ok* p_ok);
void ok_gc_resume(ok* p_ok);
bool ok_gc_mark_value(ok* p_ok, ok_value p_value);
ok_ref ok_gc_root(ok* p_ok, ok_value p_value);
bool ok_gc_unroot(ok* p_ok, ok_ref p_ref);

#ifdef __cplusplus
}
#endif // __cplusplus

#endif // OK_H
