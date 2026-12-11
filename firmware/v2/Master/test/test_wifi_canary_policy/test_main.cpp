// Host-side tests for WifiCanaryPolicy.h (#682, #687): RX-gap detection, the TSF
// phase of an event and the log throttle,
// the event ring and the keepalive interval check.

#include <unity.h>

#include "../../WifiCanaryPolicy.h"

void setUp() {}
void tearDown() {}

static void test_no_gap_under_threshold() {
  RxGapTracker t;
  RxGap g{};
  for (int64_t now = 1000000; now < 3000000; now += 50000) {
    TEST_ASSERT_FALSE(t.step(now, now - 200000, g));
  }
  TEST_ASSERT_FALSE(t.inGap);
}

static void test_gap_reported_once_with_real_length() {
  RxGapTracker t;
  RxGap g{};
  const int64_t last = 5000000;
  TEST_ASSERT_FALSE(t.step(last + 300000, last, g));
  TEST_ASSERT_FALSE(t.step(last + 450000, last, g));  // opens the gap
  TEST_ASSERT_TRUE(t.inGap);
  TEST_ASSERT_FALSE(t.step(last + 2000000, last, g));  // still silent
  TEST_ASSERT_TRUE(t.step(last + 2550000, last + 2500000, g));
  TEST_ASSERT_EQUAL_INT64(last, g.startUs);
  TEST_ASSERT_EQUAL_INT64(2500000, g.lenUs);
  TEST_ASSERT_FALSE(t.step(last + 2600000, last + 2590000, g));
}

static void test_nothing_received_yet() {
  RxGapTracker t;
  RxGap g{};
  TEST_ASSERT_FALSE(t.step(10000000, 0, g));
  TEST_ASSERT_FALSE(t.inGap);
}

static void test_tsf_back_dated_to_event() {
  TEST_ASSERT_EQUAL_INT64(9000000, wifiCanaryTsfAt(10000000, 50000000, 49000000));
  TEST_ASSERT_EQUAL_INT64(0, wifiCanaryTsfAt(0, 50000000, 49000000));
}

static void test_phase_folds_on_66000_tu() {
  TEST_ASSERT_EQUAL_UINT32(0, wifiCanaryPhaseMs(WIFI_CANARY_FOLD_US * 3));
  TEST_ASSERT_EQUAL_UINT32(1234, wifiCanaryPhaseMs(WIFI_CANARY_FOLD_US * 7 + 1234000));
  TEST_ASSERT_EQUAL_UINT32(0, wifiCanaryPhaseMs(0));
}

static void test_throttle_counts_suppressed() {
  LogThrottle th;
  TEST_ASSERT_TRUE(th.allow(0));
  TEST_ASSERT_FALSE(th.allow(500000));
  TEST_ASSERT_FALSE(th.allow(900000));
  TEST_ASSERT_EQUAL_UINT32(2, th.suppressed);
  TEST_ASSERT_TRUE(th.allow(1000000));
}

static void test_keepalive_interval_validation() {
  TEST_ASSERT_TRUE(wifiKeepaliveValid(0));
  TEST_ASSERT_TRUE(wifiKeepaliveValid(WIFI_KEEPALIVE_DEFAULT_MS));
  TEST_ASSERT_TRUE(wifiKeepaliveValid(WIFI_KEEPALIVE_MIN_MS));
  TEST_ASSERT_TRUE(wifiKeepaliveValid(WIFI_KEEPALIVE_MAX_MS));
  TEST_ASSERT_FALSE(wifiKeepaliveValid(1));
  TEST_ASSERT_FALSE(wifiKeepaliveValid(WIFI_KEEPALIVE_MIN_MS - 1));
  TEST_ASSERT_FALSE(wifiKeepaliveValid(WIFI_KEEPALIVE_MAX_MS + 1));
  TEST_ASSERT_FALSE(wifiKeepaliveValid(-1));
}

static void test_ring_keeps_the_last_eight_newest_first() {
  GapRing r;
  TEST_ASSERT_EQUAL_UINT8(0, r.count());
  for (uint32_t i = 1; i <= 11; i++) r.push(GapEvent{i, i * 10, i * 100, -50});
  TEST_ASSERT_EQUAL_UINT32(11, r.total);
  TEST_ASSERT_EQUAL_UINT8(WIFI_CANARY_RING, r.count());
  TEST_ASSERT_EQUAL_UINT32(11, r.recent(0).upMs);
  TEST_ASSERT_EQUAL_UINT32(4, r.recent(7).upMs);
}

static void test_ring_partial_fill() {
  GapRing r;
  r.push(GapEvent{5, 500, 7, -60});
  r.push(GapEvent{6, 600, 8, -61});
  TEST_ASSERT_EQUAL_UINT8(2, r.count());
  TEST_ASSERT_EQUAL_UINT32(6, r.recent(0).upMs);
  TEST_ASSERT_EQUAL_UINT32(5, r.recent(1).upMs);
}

static void test_ring_total_saturates() {
  GapRing r;
  r.total = UINT32_MAX;
  r.push(GapEvent{1, 1, 1, 0});
  TEST_ASSERT_EQUAL_UINT32(UINT32_MAX, r.total);
}

int main(int, char**) {
  UNITY_BEGIN();
  RUN_TEST(test_no_gap_under_threshold);
  RUN_TEST(test_gap_reported_once_with_real_length);
  RUN_TEST(test_nothing_received_yet);
  RUN_TEST(test_tsf_back_dated_to_event);
  RUN_TEST(test_phase_folds_on_66000_tu);
  RUN_TEST(test_throttle_counts_suppressed);
  RUN_TEST(test_keepalive_interval_validation);
  RUN_TEST(test_ring_keeps_the_last_eight_newest_first);
  RUN_TEST(test_ring_partial_fill);
  RUN_TEST(test_ring_total_saturates);
  return UNITY_END();
}
