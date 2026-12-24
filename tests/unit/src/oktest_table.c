
#include <stdlib.h>
#include <unity.h>

#include <ok/ok_specs.h>
#include <okmap.h>
#include <okspecs.h>

#define ARE_U_KEY_EQUAL(lhs, rhs) (lhs == rhs)
#define GET_U_HASH(key) (key)

MAP_DECLARE(test_table, uint32_t, uint32_t, uint32_t, uint32_t)

#define TT_IS_KEY_EMPTY(key, userdata) ((key) == UINT32_MAX)
#define TT_SET_KEY_EMPTY(key, userdata)                                                                                \
  do {                                                                                                                 \
    *(key) = UINT32_MAX;                                                                                               \
  } while (0)

#define TT_KEY_CLONE(probe, userdata) (probe)
#define TT_KEY_DEINIT(key, userdata)
#define TT_VALUE_DEINIT(value, userdata)
#define TT_PROBE_HASH(probe, userdata) (probe)
#define TT_PROBE_MATCHES(probe, key, userdata) ((probe) == (key))

MAP_DEFINE(test_table,
           uint32_t,
           uint32_t,
           uint32_t,
           uint32_t,
           TT_IS_KEY_EMPTY,
           TT_SET_KEY_EMPTY,
           TT_KEY_CLONE,
           TT_KEY_DEINIT,
           TT_VALUE_DEINIT,
           TT_PROBE_HASH,
           TT_PROBE_MATCHES)

test_table table;

ok_specs specs = {0};
allocators alloc = {0};

void setUp() {
  patch_specs(&specs);
  alloc = create_raw_allocators_wrapper(&specs.allocators);
  test_table_init(&table, &alloc, NULL);
}

void tearDown() {
  test_table_deinit(&table);
}

void test_init_state() {
  TEST_ASSERT_EQUAL_UINT32(0, table.count);
  TEST_ASSERT_EQUAL_UINT32(0, table.capacity);
  TEST_ASSERT_NULL(table.keys);
  TEST_ASSERT_NULL(table.values);
  TEST_ASSERT_NULL(table.hashes);
}

void test_set_1_remove_1() {
  const uint32_t old_count = table.count;
  const uint32_t expected_count_after_add = old_count + 1;
  const uint32_t expected_count_after_remove = old_count;
  const uint32_t key = 67;
  const uint32_t value = 69;
  TEST_ASSERT_TRUE(test_table_set(&table, key, value));
  TEST_ASSERT_EQUAL_UINT32(expected_count_after_add, table.count);
  TEST_ASSERT_GREATER_OR_EQUAL_UINT32(table.count, table.capacity);

  const uint32_t* retrived = test_table_get(&table, key);
  TEST_ASSERT_NOT_NULL(retrived);
  TEST_ASSERT_EQUAL_UINT32(value, *retrived);

  TEST_ASSERT_TRUE(test_table_remove(&table, key));
  TEST_ASSERT_NULL(test_table_get(&table, key));
  TEST_ASSERT_EQUAL_UINT32(expected_count_after_remove, table.count);
}

void test_set_set_retrive_remove() {
  const uint32_t old_count = table.count;
  const uint32_t expected_count_after_add = old_count + 1;
  const uint32_t expected_count_after_remove = old_count;

  TEST_ASSERT_TRUE(test_table_set(&table, 67, 69));
  TEST_ASSERT_EQUAL_UINT32(expected_count_after_add, table.count);
  {
    const uint32_t* retrived = test_table_get(&table, 67);
    TEST_ASSERT_NOT_NULL(retrived);
    TEST_ASSERT_EQUAL_UINT32(69, *retrived);
  }
  TEST_ASSERT_TRUE(test_table_set(&table, 67, 101));
  TEST_ASSERT_EQUAL_UINT32(expected_count_after_add, table.count);
  const uint32_t* retrived = test_table_get(&table, 67);
  TEST_ASSERT_NOT_NULL(retrived);
  TEST_ASSERT_EQUAL_UINT32(101, *retrived);

  TEST_ASSERT_TRUE(test_table_remove(&table, 67));
  TEST_ASSERT_NULL(test_table_get(&table, 67));
  TEST_ASSERT_EQUAL_UINT32(expected_count_after_remove, table.count);
}

void test_set_a_set_b_remove_a_retrive_b_clear() {
  const uint32_t old_count = table.count;
  const uint32_t expected_count_after_a_add = old_count + 1;
  const uint32_t expected_count_after_b_add = expected_count_after_a_add + 1;
  const uint32_t expected_count_after_a_remove = expected_count_after_a_add;
  const uint32_t expected_count_after_all_remove = old_count;

  TEST_ASSERT_TRUE(test_table_set(&table, 'a', 'a'));
  TEST_ASSERT_EQUAL_UINT32(expected_count_after_a_add, table.count);
  TEST_ASSERT_TRUE(test_table_set(&table, 'b', 'b'));
  TEST_ASSERT_EQUAL_UINT32(expected_count_after_b_add, table.count);
  {
    const uint32_t* a = test_table_get(&table, 'a');
    const uint32_t* b = test_table_get(&table, 'b');
    TEST_ASSERT_NOT_NULL(a);
    TEST_ASSERT_NOT_NULL(b);
    TEST_ASSERT_EQUAL_UINT32('a', *a);
    TEST_ASSERT_EQUAL_UINT32('b', *b);
  }
  TEST_ASSERT_TRUE(test_table_remove(&table, 'a'));
  TEST_ASSERT_EQUAL_UINT32(expected_count_after_a_remove, table.count);
  const uint32_t* b = test_table_get(&table, 'b');
  TEST_ASSERT_NOT_NULL(b);
  TEST_ASSERT_EQUAL_UINT32('b', *b);
  TEST_ASSERT_NULL(test_table_get(&table, 'a'));
  TEST_ASSERT_TRUE(test_table_remove(&table, 'b'));
  TEST_ASSERT_NULL(test_table_get(&table, 'b'));
  TEST_ASSERT_EQUAL_UINT32(expected_count_after_all_remove, table.count);
}

void test_set_1000_remove_1000() {
  const uint32_t old_count = table.count;
  const uint32_t expected_count_after_add = old_count + 1000;
  const uint32_t expected_count_after_remove = old_count;
  for (uint32_t i = 0; i < 1000; ++i) {
    const uint32_t c = i + 1;
    TEST_ASSERT_TRUE(test_table_set(&table, i, c));
    TEST_ASSERT_EQUAL_UINT32(old_count + c, table.count);
    TEST_ASSERT_GREATER_OR_EQUAL_UINT32(table.count, table.capacity);
  }
  TEST_ASSERT_EQUAL_UINT32(expected_count_after_add, table.count);

  for (uint32_t i = 0; i < 1000; ++i) {
    const uint32_t c = i + 1;
    const uint32_t* retrived = test_table_get(&table, i);
    TEST_ASSERT_NOT_NULL(retrived);
    TEST_ASSERT_EQUAL_UINT32(c, *retrived);
  }

  for (uint32_t i = 0; i < 1000; ++i) {
    const uint32_t c = i + 1;
    TEST_ASSERT_TRUE(test_table_remove(&table, i));
    TEST_ASSERT_NULL(test_table_get(&table, i));
  }
  TEST_ASSERT_EQUAL_UINT32(expected_count_after_remove, table.count);
}

void test_set_1_invalid_get_clear() {
  test_table_deinit(&table);
  test_table_init(&table, &alloc, NULL);
  test_init_state();

  TEST_ASSERT_TRUE(test_table_set(&table, 67, 69));
  TEST_ASSERT_NOT_NULL(test_table_get(&table, 67));
  TEST_ASSERT_NULL(test_table_get(&table, 69));
}

#define TTC_PROBE_HASH(key, userdata) (67)

MAP_DECLARE(test_table_collision, uint32_t, uint32_t, uint32_t, uint32_t)
MAP_DEFINE(test_table_collision,
           uint32_t,
           uint32_t,
           uint32_t,
           uint32_t,
           TT_IS_KEY_EMPTY,
           TT_SET_KEY_EMPTY,
           TT_KEY_CLONE,
           TT_KEY_DEINIT,
           TT_VALUE_DEINIT,
           TTC_PROBE_HASH,
           TT_PROBE_MATCHES)

void test_set_a_set_b_retrive_a_retrive_b_clear_collision() {
  test_table_collision table;
  test_table_collision_init(&table, &alloc, NULL);
  const uint32_t old_count = table.count;
  const uint32_t expected_count_after_a_add = old_count + 1;
  const uint32_t expected_count_after_b_add = expected_count_after_a_add + 1;
  const uint32_t expected_count_after_a_remove = expected_count_after_a_add;
  const uint32_t expected_count_after_all_remove = old_count;

  TEST_ASSERT_TRUE(test_table_collision_set(&table, 'a', 'a'));
  TEST_ASSERT_EQUAL_UINT32(expected_count_after_a_add, table.count);
  TEST_ASSERT_TRUE(test_table_collision_set(&table, 'b', 'b'));
  TEST_ASSERT_EQUAL_UINT32(expected_count_after_b_add, table.count);
  {
    const uint32_t* a = test_table_collision_get(&table, 'a');
    const uint32_t* b = test_table_collision_get(&table, 'b');
    TEST_ASSERT_NOT_NULL(a);
    TEST_ASSERT_NOT_NULL(b);
    TEST_ASSERT_EQUAL_UINT32('a', *a);
    TEST_ASSERT_EQUAL_UINT32('b', *b);
  }
  TEST_ASSERT_TRUE(test_table_collision_remove(&table, 'a'));
  TEST_ASSERT_EQUAL_UINT32(expected_count_after_a_remove, table.count);
  TEST_ASSERT_TRUE(test_table_collision_remove(&table, 'b'));
  TEST_ASSERT_EQUAL_UINT32(expected_count_after_all_remove, table.count);
  test_table_collision_deinit(&table);
}

void freekv(uint32_t** p_kv, allocators* p_alloc) {
  p_alloc->release(p_alloc, *p_kv);
  *p_kv = NULL;
}

int main() {
  UNITY_BEGIN();
  RUN_TEST(test_init_state);
  RUN_TEST(test_set_1_remove_1);
  RUN_TEST(test_set_set_retrive_remove);
  RUN_TEST(test_set_a_set_b_remove_a_retrive_b_clear);
  RUN_TEST(test_set_1000_remove_1000);
  RUN_TEST(test_set_1_invalid_get_clear);
  RUN_TEST(test_set_a_set_b_retrive_a_retrive_b_clear_collision);
  return UNITY_END();
}
