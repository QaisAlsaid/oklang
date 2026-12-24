#include <ok/ok.h>

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

static int g_destructor_calls = 0;
static int g_vector_destructor_calls = 0;

static uint64_t g_user_value_lower_limit = 0;
static uint64_t g_user_value_upper_limit = OK_USER_VALUE_MAX;
static void* g_user_ptr = &g_user_value_lower_limit;

struct immortal_ref {
  ok_value value;
  ok_ref ref;
};

static std::vector<immortal_ref> g_immortalized_refs{};

static ok_value native_add(ok* p_ok, uint8_t argc, const ok_value* argv) {
  (void)p_ok;

  assert(argc == 2);
  assert(ok_value_is_number(argv[0]));
  assert(ok_value_is_number(argv[1]));

  double a = ok_value_as_number(argv[0]);
  double b = ok_value_as_number(argv[1]);

  return ok_value_number(a + b);
}

static ok_value native_echo(ok* p_ok, uint8_t argc, const ok_value* argv) {
  (void)p_ok;

  assert(argc == 1);

  return argv[0];
}

static ok_value native_fail(ok* p_ok, uint8_t argc, const ok_value* argv) {
  (void)argc;
  (void)argv;

  ok_native_error(p_ok, ok_create_string_view("native failure expected", OK_STRING_VIEW_CALCULATE_LENGTH, true));

  return ok_value_null();
}

static ok_value native_apply(ok* p_ok, uint8_t argc, const ok_value* argv) {
  assert(argc == 2);
  assert(ok_value_is_native_function(argv[0]) || ok_value_is_function(argv[0]));
  assert(ok_value_is_number(argv[1]));

  ok_value arg = argv[1];
  ok_value result = ok_value_null();

  if (!ok_call(p_ok, argv[0], 1, &arg, &result)) {
    return ok_value_null();
  }

  return result;
}

static void native_destructor(void* ptr) {
  assert(ptr != nullptr);

  int* value = static_cast<int*>(ptr);
  assert(*value == 44);

  delete value;
  g_destructor_calls++;
}

static ok_value native_get_opaque(ok* p_ok, uint8_t argc, const ok_value* argv) {
  (void)p_ok;

  assert(argc == 1);
  assert(ok_value_is_native_value(argv[0]));

  void* ptr = ok_value_as_native_value(argv[0]);
  assert(ptr != nullptr);

  int* value = static_cast<int*>(ptr);
  assert(*value == 44);

  return ok_value_number(static_cast<double>(*value));
}

static void native_vector_destructor(void* ptr) {
  assert(ptr != nullptr);
  auto* vector = static_cast<std::vector<ok_value>*>(ptr);
  delete vector;
  g_vector_destructor_calls++;
}

static bool native_vector_tracer(ok* p_ok, void* ptr) {
  assert(ptr != nullptr);
  auto* vector = static_cast<std::vector<ok_value>*>(ptr);
  for (auto val : *vector) {
    assert(ok_gc_mark_value(p_ok, val));
  }
  return true;
}

static ok_value native_vector_create(ok* p_ok, uint8_t argc, const ok_value* argv) {
  (void)p_ok;

  assert(argc == 0);
  auto* vector = new std::vector<ok_value>{};
  ok_value vector_value = ok_native_value_new(p_ok, vector, native_vector_destructor, native_vector_tracer);
  assert(ok_value_is_object(vector_value));
  assert(ok_value_as_native_value(vector_value) == vector);
  return vector_value;
}

static ok_value native_vector_push(ok* p_ok, uint8_t argc, const ok_value* argv) {
  (void)p_ok;

  assert(argc == 2);
  assert(ok_value_is_native_value(argv[0]));

  void* ptr = ok_value_as_native_value(argv[0]);
  assert(ptr != nullptr);

  auto* vector = static_cast<std::vector<ok_value>*>(ptr);
  vector->push_back(argv[1]);
  return ok_value_null();
}

static ok_value native_vector_pop(ok* p_ok, uint8_t argc, const ok_value* argv) {
  (void)p_ok;

  assert(argc == 1);
  assert(ok_value_is_native_value(argv[0]));

  void* ptr = ok_value_as_native_value(argv[0]);
  assert(ptr != nullptr);

  auto* vector = static_cast<std::vector<ok_value>*>(ptr);
  if (vector->empty()) {
    return ok_value_null();
  }
  ok_value v = vector->back();
  vector->pop_back();
  return v;
}

static ok_value native_immortalize(ok* p_ok, uint8_t argc, const ok_value* argv) {
  (void)p_ok;

  assert(argc == 1);
  assert(ok_value_is_object(argv[0]));

  ok_ref r = ok_gc_root(p_ok, argv[0]);
  assert(OK_IS_REF_VALID(r));
  g_immortalized_refs.push_back({argv[0], r});

  return ok_value_null();
}

static ok_value native_ensure_belongings(ok* p_ok, uint8_t argc, const ok_value* argv) {
  (void)p_ok;

  assert(argc == 3);
  assert(ok_value_is_user(argv[0]));
  assert(ok_value_is_user(argv[1]));
  assert(ok_value_is_user(argv[2]));

  assert(ok_value_as_user(argv[0]) == g_user_value_lower_limit);
  assert(ok_value_as_user(argv[1]) == g_user_value_upper_limit);
  assert(ok_value_as_user_ptr(argv[2]) == g_user_ptr);

  return ok_value_null();
}

static void* test_allocate(size_t size) {
  return std::malloc(size);
}

static void* test_reallocate(void* ptr, size_t new_size) {
  return std::realloc(ptr, new_size);
}

static void test_release(void* ptr) {
  std::free(ptr);
}

int main() {
  ok_specs specs = {};
  specs.allocators.allocate = test_allocate;
  specs.allocators.reallocate = test_reallocate;
  specs.allocators.release = test_release;

  ok* vm = ok_create(specs);
  assert(vm != nullptr);

  ok_value null_value = ok_value_null();
  ok_value true_value = ok_value_bool(true);
  ok_value false_value = ok_value_bool(false);
  ok_value number_value = ok_value_number(123.5);

  assert(ok_value_is_null(null_value));

  assert(ok_value_is_bool(true_value));
  assert(ok_value_is_bool(false_value));
  assert(ok_value_as_bool(true_value));
  assert(!ok_value_as_bool(false_value));

  assert(ok_value_is_number(number_value));
  assert(ok_value_as_number(number_value) == 123.5);

  assert(!ok_value_is_object(number_value));
  assert(!ok_value_is_string(number_value));

  ok_string_view hello = ok_create_string_view("hello", OK_STRING_VIEW_CALCULATE_LENGTH, true);

  ok_value hello_value = ok_value_string(vm, hello);

  assert(ok_value_is_object(hello_value));
  assert(ok_value_is_string(hello_value));

  ok_cstring_view hello_result = ok_value_as_string(hello_value);

  assert(hello_result.chars != nullptr);
  assert(std::strcmp(hello_result.chars, "hello") == 0);

  ok_cstring_view_deinit(&hello_result);

  assert(ok_global_define(
      vm, ok_create_string_view("host_number", OK_STRING_VIEW_CALCULATE_LENGTH, true), ok_value_number(44), false));

  assert(ok_global_define(
      vm, ok_create_string_view("host_mutable", OK_STRING_VIEW_CALCULATE_LENGTH, true), ok_value_number(10), true));

  assert(ok_global_define_native_function(
      vm, ok_create_string_view("host_add", OK_STRING_VIEW_CALCULATE_LENGTH, true), 2, native_add));

  assert(ok_global_define_native_function(
      vm, ok_create_string_view("host_echo", OK_STRING_VIEW_CALCULATE_LENGTH, true), 1, native_echo));

  assert(ok_global_define_native_function(
      vm, ok_create_string_view("host_fail", OK_STRING_VIEW_CALCULATE_LENGTH, true), 0, native_fail));

  assert(ok_global_define_native_function(
      vm, ok_create_string_view("host_apply", OK_STRING_VIEW_CALCULATE_LENGTH, true), 2, native_apply));

  int* userdata = new int(44);

  ok_value native_value = ok_native_value_new(vm, userdata, native_destructor, NULL);

  assert(ok_value_is_native_value(native_value));
  assert(ok_value_as_native_value(native_value) == userdata);

  assert(ok_global_define(
      vm, ok_create_string_view("host_object", OK_STRING_VIEW_CALCULATE_LENGTH, true), native_value, false));

  assert(ok_global_define_native_function(
      vm, ok_create_string_view("host_get_object", OK_STRING_VIEW_CALCULATE_LENGTH, true), 1, native_get_opaque));

  ok_value global_value = ok_value_null();

  assert(ok_global_get(vm, ok_create_string_view("host_number", OK_STRING_VIEW_CALCULATE_LENGTH, true), &global_value));

  assert(ok_value_is_number(global_value));
  assert(ok_value_as_number(global_value) == 44);

  assert(
      ok_global_get(vm, ok_create_string_view("host_mutable", OK_STRING_VIEW_CALCULATE_LENGTH, true), &global_value));

  assert(ok_value_is_number(global_value));
  assert(ok_value_as_number(global_value) == 10);

  assert(!ok_global_get(
      vm, ok_create_string_view("does_not_exist", OK_STRING_VIEW_CALCULATE_LENGTH, true), &global_value));

  assert(ok_value_is_null(global_value));

  assert(ok_global_define_native_function(
      vm, ok_create_string_view("host_vector_create", OK_STRING_VIEW_CALCULATE_LENGTH, true), 0, native_vector_create));
  assert(ok_global_define_native_function(
      vm, ok_create_string_view("host_vector_push", OK_STRING_VIEW_CALCULATE_LENGTH, true), 2, native_vector_push));
  assert(ok_global_define_native_function(
      vm, ok_create_string_view("host_vector_pop", OK_STRING_VIEW_CALCULATE_LENGTH, true), 1, native_vector_pop));

  assert(ok_global_define_native_function(
      vm, ok_create_string_view("host_immortalize", OK_STRING_VIEW_CALCULATE_LENGTH, true), 1, native_immortalize));

  assert(ok_global_define(vm,
                          ok_create_string_view("host_value_lower", OK_STRING_VIEW_CALCULATE_LENGTH, true),
                          ok_value_user(g_user_value_lower_limit),
                          false));
  assert(ok_global_define(vm,
                          ok_create_string_view("host_value_upper", OK_STRING_VIEW_CALCULATE_LENGTH, true),
                          ok_value_user(g_user_value_upper_limit),
                          false));
  assert(ok_global_define(vm,
                          ok_create_string_view("host_ptr", OK_STRING_VIEW_CALCULATE_LENGTH, true),
                          ok_value_user_ptr(g_user_ptr),
                          false));

  assert(ok_global_define_native_function(
      vm,
      ok_create_string_view("host_ensure_belongings", OK_STRING_VIEW_CALCULATE_LENGTH, true),
      3,
      native_ensure_belongings));

  const char* code = R"(
    glob fu multiply(a, b) {
      return a * b;
    }

    let a = host_add(22, 22);
    if a != 44 { print "bad: add"; }

    if host_number != 44 { print "bad: number"; }

    host_mutable = 99;
    if host_mutable != 99 { print "bad: mutable"; }

    let echoed = host_echo("hello");
    if echoed != "hello" { print "bad: echo"; }

    let object_value = host_get_object(host_object);
    if object_value != 44 { print "bad: object"; }

    glob fu double_it(x) {
      return x * 2;
    }

    let applied = host_apply(double_it, 21);
    if applied != 42 { print "bad: apply"; }
    
    glob let g_vec = host_vector_create();
    
    host_vector_push(g_vec, "hello");
    host_vector_push(g_vec, "bad");
    let _bad = host_vector_pop(g_vec);
    if _bad != "bad" {
      print "bad: vector pop bad";
    }
    host_vector_push(g_vec, "world!");

    let l_vec = host_vector_create();
    host_vector_push(l_vec, "death");
    host_immortalize("life");
    host_immortalize(fu () {
      return "living";
    });

    host_ensure_belongings(host_value_lower, host_value_upper, host_ptr);
  )";

  ok_source source = {
      .from = OK_FROM_FILE,
      .code = code,
      .path = "embed",
  };

  ok_result result = ok_run(vm, source);

  assert(result == OK);

  ok_value multiply = ok_value_null();

  assert(ok_global_get(vm, ok_create_string_view("multiply", OK_STRING_VIEW_CALCULATE_LENGTH, true), &multiply));

  assert(ok_value_is_function(multiply));

  ok_value multiply_args[] = {
      ok_value_number(6),
      ok_value_number(7),
  };

  ok_value multiply_result = ok_value_null();

  assert(ok_call(vm, multiply, 2, multiply_args, &multiply_result));

  assert(ok_value_is_number(multiply_result));
  assert(ok_value_as_number(multiply_result) == 42);

  ok_value host_add = ok_value_null();

  assert(ok_global_get(vm, ok_create_string_view("host_add", OK_STRING_VIEW_CALCULATE_LENGTH, true), &host_add));

  ok_value add_args[] = {
      ok_value_number(22),
      ok_value_number(22),
  };

  ok_value add_result = ok_value_null();

  assert(ok_call(vm, host_add, 2, add_args, &add_result));

  assert(ok_value_is_number(add_result));
  assert(ok_value_as_number(add_result) == 44);

  ok_value g_vec = ok_value_null();
  assert(ok_global_get(vm, ok_create_string_view("g_vec", OK_STRING_VIEW_CALCULATE_LENGTH, true), &g_vec));
  assert(ok_value_is_native_value(g_vec));
  auto* vec = static_cast<std::vector<ok_value>*>(ok_value_as_native_value(g_vec));
  assert(vec != nullptr);
  assert(vec->size() == 2);
  assert(ok_value_is_string(vec->at(0)));
  assert(ok_value_is_string(vec->at(1)));
  ok_cstring_view hello_str = ok_value_as_string(vec->at(0));
  ok_cstring_view world_str = ok_value_as_string(vec->at(1));
  assert(std::strcmp(hello_str.chars, "hello") == 0);
  assert(std::strcmp(world_str.chars, "world!") == 0);

  assert(g_immortalized_refs.size() == 2);
  assert(ok_value_is_string(g_immortalized_refs.at(0).value));
  assert(ok_value_is_function(g_immortalized_refs.at(1).value));
  ok_cstring_view life = ok_value_as_string(g_immortalized_refs.at(0).value);
  ok_value life_result;
  assert(ok_call(vm, g_immortalized_refs.at(1).value, 0, NULL, &life_result));
  assert(ok_value_is_string(life_result));
  assert(std::strcmp(ok_value_as_string(life_result).chars, "living") == 0);
  for (auto ref : g_immortalized_refs) {
    assert(ok_gc_unroot(vm, ref.ref));
  }
  g_immortalized_refs.clear();

  ok_value bad_args[] = {
      ok_value_number(1),
  };

  ok_value bad_result = ok_value_number(123);

  assert(!ok_call(vm, host_add, 1, bad_args, &bad_result));
  assert(ok_value_is_null(bad_result));

  ok_value host_fail = ok_value_null();

  assert(ok_global_get(vm, ok_create_string_view("host_fail", OK_STRING_VIEW_CALCULATE_LENGTH, true), &host_fail));

  ok_value fail_result = ok_value_number(123);

  assert(!ok_call(vm, host_fail, 0, nullptr, &fail_result));
  assert(ok_value_is_null(fail_result));

  ok_value echo = ok_value_null();

  assert(ok_global_get(vm, ok_create_string_view("host_echo", OK_STRING_VIEW_CALCULATE_LENGTH, true), &echo));

  ok_value echo_args[] = {
      ok_value_number(123),
  };

  ok_value echo_result = ok_value_null();

  assert(ok_call(vm, echo, 1, echo_args, &echo_result));

  assert(ok_value_is_number(echo_result));
  assert(ok_value_as_number(echo_result) == 123);

  const char* error_code = "host_fail();\n";

  ok_source error_source = {
      .from = OK_FROM_FILE,
      .code = error_code,
      .path = "embed",
  };

  ok_value debug_global = ok_value_null();

  assert(ok_global_get(vm, ok_create_string_view("host_add", OK_STRING_VIEW_CALCULATE_LENGTH, true), &debug_global));

  assert(ok_value_is_native_function(debug_global));

  result = ok_run(vm, error_source);

  assert(result == OK_RUNTIME_ERROR);

  const char* callback_error_code = R"(
    glob fu failure_expected(x) {
      return x + "not a number";
    }

    host_apply(failure_expected, 1);
  )";

  ok_source callback_error_source = {
      .from = OK_FROM_FILE,
      .code = callback_error_code,
      .path = "embed",
  };

  result = ok_run(vm, callback_error_source);

  assert(result == OK_RUNTIME_ERROR);

  assert(ok_global_get(vm, ok_create_string_view("host_add", OK_STRING_VIEW_CALCULATE_LENGTH, true), &debug_global));

  assert(ok_value_is_native_function(debug_global));

  ok_value recover_args[] = {
      ok_value_number(1),
      ok_value_number(2),
  };

  ok_value recover_result = ok_value_null();

  assert(ok_call(vm, debug_global, 2, recover_args, &recover_result));

  assert(ok_value_as_number(recover_result) == 3);

  assert(g_vector_destructor_calls == 1);
  ok_free(vm);

  assert(g_destructor_calls == 1);
  assert(g_vector_destructor_calls == 2);

  std::puts("embedding API: OK");
  return 0;
}
