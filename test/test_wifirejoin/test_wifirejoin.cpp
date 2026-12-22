#include <unity.h>
#include "WifiRejoin.h"

using namespace WifiRejoin;
void setUp() {}
void tearDown() {}

// #60: only a count used to end the scan, so one failure stopped them all.
static void test_a_failed_scan_ends_so_the_next_can_start() {
  TEST_ASSERT_TRUE(scanEnded(SCAN_FAILED));
}
static void test_a_running_scan_is_left_alone() {
  TEST_ASSERT_FALSE(scanEnded(SCAN_RUNNING));
}
static void test_any_count_ends_the_scan() {
  TEST_ASSERT_TRUE(scanEnded(0));
  TEST_ASSERT_TRUE(scanEnded(12));
}
// #60: associated without an address, as after an AP restart, must join again.
static void test_no_working_link_always_joins() {
  TEST_ASSERT_EQUAL(Action::join, onApFound(false, true));
  TEST_ASSERT_EQUAL(Action::join, onApFound(false, false));
}
static void test_a_working_link_only_moves_to_another_ap() {
  TEST_ASSERT_EQUAL(Action::none, onApFound(true, true));
  TEST_ASSERT_EQUAL(Action::roam, onApFound(true, false));
}

int main() {
  UNITY_BEGIN();
  RUN_TEST(test_a_failed_scan_ends_so_the_next_can_start);
  RUN_TEST(test_a_running_scan_is_left_alone);
  RUN_TEST(test_any_count_ends_the_scan);
  RUN_TEST(test_no_working_link_always_joins);
  RUN_TEST(test_a_working_link_only_moves_to_another_ap);
  return UNITY_END();
}
