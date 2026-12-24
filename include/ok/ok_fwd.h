#ifndef OK_FWD_H
#define OK_FWD_H

#ifdef __cplusplus
extern "C" {
#endif //__cplusplus

#include <stdbool.h>
#include <stdint.h>

// TODO: find a better place
#define OK_USER_VALUE_MAX ((UINT64_C(1) << 48) - 1)

typedef uint64_t ok_value;
typedef uint32_t ok_ref;

typedef struct ok_allocators ok_allocators;
typedef struct ok_specs ok_specs;
typedef struct ok ok;
typedef struct ok_native_type ok_native_type;

typedef ok_value (*ok_native_fn)(ok* p_ok, uint8_t p_argc, const ok_value* p_argv);
typedef void (*ok_native_destructor)(void* p_userdata);
typedef bool (*ok_native_tracer)(ok* p_ok, void* p_userdata);

#ifdef __cplusplus
}
#endif

#endif // OK_FWD_H
