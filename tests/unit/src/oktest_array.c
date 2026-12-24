#include <stdlib.h>
#include <unity.h>

// TODO: grow overflow.
// injected allocation failure (when we implement custom allocators).

#include <ok/ok_specs.h>
#include <okarray.h>
#include <okspecs.h>

ARRAY_DECLARE(test_array, uint32_t)
ARRAY_DEFINE(test_array, uint32_t, ARRAY_DEFAULT_TYPE_DEINIT)

test_array array;
ok_specs specs = {0};
allocators alloc = {0};

void setUp() {
  patch_specs(&specs);
  alloc = create_raw_allocators_wrapper(&specs.allocators);
  test_array_init(&array, &alloc, NULL);
}

void tearDown() {
  test_array_deinit(&array);
}

static void test_init_state() {
  TEST_ASSERT_NULL(array.data);
  TEST_ASSERT_EQUAL_UINT32(0, array.count);
  TEST_ASSERT_EQUAL_UINT32(0, array.capacity);
}

static void test_append_1_remove_1() {
  const uint32_t old_count = array.count;
  const uint32_t expected_count_after_append = old_count + 1;
  const uint32_t expected_count_after_remove = old_count;
  TEST_ASSERT_TRUE(test_array_append(&array, 69));
  TEST_ASSERT_NOT_NULL(array.data);
  TEST_ASSERT_GREATER_OR_EQUAL_UINT32(array.count, array.capacity);
  TEST_ASSERT_EQUAL_UINT32(expected_count_after_append, array.count);
  TEST_ASSERT_EQUAL_UINT32(69, array.data[array.count - 1]);
  TEST_ASSERT_TRUE(test_array_pop(&array));
  TEST_ASSERT_NOT_NULL(array.data);
  TEST_ASSERT_EQUAL_UINT32(expected_count_after_remove, array.count);
}

static void test_append_100_remove_100() {
  const uint32_t old_count = array.count;
  const uint32_t expected_count_after_append = old_count + 100;
  const uint32_t expected_count_after_remove = old_count;

  for (uint32_t i = 0; i < 100; ++i) {
    const uint32_t c = i + 1;
    test_array_append(&array, c);
    TEST_ASSERT_NOT_NULL(array.data);
    TEST_ASSERT_EQUAL_UINT32(old_count + c, array.count);
    TEST_ASSERT_GREATER_OR_EQUAL_UINT32(array.count, array.capacity);
  }
  TEST_ASSERT_EQUAL_UINT32(expected_count_after_append, array.count);

  for (uint32_t i = 0; i < 100; ++i) {
    const uint32_t c = i + 1;
    TEST_ASSERT_TRUE(test_array_pop(&array));
    TEST_ASSERT_NOT_NULL(array.data);
    TEST_ASSERT_EQUAL_UINT32(expected_count_after_append - c, array.count);
    TEST_ASSERT_GREATER_OR_EQUAL_UINT32(expected_count_after_append - c, array.capacity);
  }
  TEST_ASSERT_EQUAL_UINT32(expected_count_after_remove, array.count);
}

static void test_append_n_1_remove_1() {
  const uint32_t old_count = array.count;
  const uint32_t expected_count_after_append = old_count + 1;
  const uint32_t expected_count_after_remove = old_count;
  const uint32_t elem = 69;
  TEST_ASSERT_TRUE(test_array_append_n(&array, &elem, 1));
  TEST_ASSERT_NOT_NULL(array.data);
  TEST_ASSERT_EQUAL_UINT32(expected_count_after_append, array.count);
  TEST_ASSERT_GREATER_OR_EQUAL_UINT32(array.count, array.capacity);
  TEST_ASSERT_TRUE(test_array_pop(&array));
  TEST_ASSERT_NOT_NULL(array.data);
  TEST_ASSERT_EQUAL_UINT32(expected_count_after_remove, array.count);
}

static void test_append_n_1000_remove_1000() {
  const uint32_t old_count = array.count;
  const uint32_t expected_count_after_append = old_count + 1000;
  const uint32_t expected_count_after_remove = old_count;
  uint32_t elements[1000];
  for (uint32_t i = 0; i < 1000; ++i) {
    elements[i] = i + 1;
  }
  TEST_ASSERT_TRUE(test_array_append_n(&array, elements, 1000));
  TEST_ASSERT_NOT_NULL(array.data);
  TEST_ASSERT_EQUAL_UINT32(expected_count_after_append, array.count);
  TEST_ASSERT_GREATER_OR_EQUAL_UINT32(array.count, array.capacity);
  const uint32_t old_cap = array.capacity;
  for (uint32_t i = 0; i < 1000; ++i) {
    TEST_ASSERT_EQUAL_UINT32(i + 1, array.data[old_count + i]);
  }
  TEST_ASSERT_TRUE(test_array_remove(&array, old_count, array.count));
  TEST_ASSERT_NOT_NULL(array.data);
  TEST_ASSERT_EQUAL_UINT32(expected_count_after_remove, array.count);
  TEST_ASSERT_EQUAL_UINT32(old_cap, array.capacity);
}

static void test_grow() {
  uint32_t old_capacity = array.capacity;
  uint32_t new_capacity = array_calc_grow_capacity(old_capacity, 0, array.max_elements);
  TEST_ASSERT_TRUE(test_array_grow(&array, new_capacity));
  TEST_ASSERT_EQUAL_UINT32(new_capacity, array.capacity);

  test_array_deinit(&array);
  test_array_init(&array, &alloc, NULL);
  test_init_state();
}

static void test_invalid_remove() {
  test_array_deinit(&array);
  test_array_init(&array, &alloc, NULL);
  test_init_state();

  TEST_ASSERT_FALSE(test_array_remove(&array, 1, 1));
  TEST_ASSERT_FALSE(test_array_remove(&array, 1, 0));
}

void deinit(int** p_int, allocators* alloc) {
  alloc->release(alloc, *p_int);
  *p_int = NULL;
}

ARRAY_DECLARE(needsfree, int*)
ARRAY_DEFINE(needsfree, int*, deinit)

void test_deinit() {
  needsfree arr;
  needsfree_init(&arr, &alloc, &alloc);
  for (uint32_t i = 0; i < 1000; ++i) {
    TEST_ASSERT_TRUE(needsfree_append(&arr, malloc(sizeof(int))));
  }
  needsfree_deinit(&arr); // if test fail there will be a leak and asan will trigger.
}

int main(void) {
  UNITY_BEGIN();

  RUN_TEST(test_init_state);
  RUN_TEST(test_append_1_remove_1);
  RUN_TEST(test_append_100_remove_100);
  RUN_TEST(test_append_n_1_remove_1);
  RUN_TEST(test_append_n_1000_remove_1000);
  RUN_TEST(test_grow);
  RUN_TEST(test_invalid_remove);
  RUN_TEST(test_deinit);

  return UNITY_END();
}
