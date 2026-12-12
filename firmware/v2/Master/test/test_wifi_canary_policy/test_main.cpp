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

static void test_stamp_survives_the_32_bit_wrap() {
  const int64_t base = 4294967296LL * 3 - 100000;  // 100 ms before a wrap
  const uint32_t st = wifiCanaryStamp(base);
  TEST_ASSERT_EQUAL_INT64(base, wifiCanaryStampTime(st, base + 500000));  // across the wrap
  TEST_ASSERT_EQUAL_INT64(base, wifiCanaryStampTime(st, base));
  TEST_ASSERT_EQUAL_INT64(0, wifiCanaryStampTime(0, base));
  TEST_ASSERT_EQUAL_UINT32(1, wifiCanaryStamp(4294967296LL * 2));  // 0 is "none"
}

static void test_gap_across_the_wrap_has_its_real_length() {
  RxGapTracker t;
  RxGap g{};
  const int64_t last = 4294967296LL - 100000;
  const uint32_t st = wifiCanaryStamp(last);
  int64_t now = last + 600000;
  TEST_ASSERT_FALSE(t.step(now, wifiCanaryStampTime(st, now), g));  // opens
  now = last + 2000000;
  TEST_ASSERT_FALSE(t.step(now, wifiCanaryStampTime(st, now), g));
  const int64_t next = last + 2500000;
  now = next + 1000;
  TEST_ASSERT_TRUE(t.step(now, wifiCanaryStampTime(wifiCanaryStamp(next), now), g));
  TEST_ASSERT_EQUAL_INT64(2500000, g.lenUs);
}

static void test_no_gap_is_recorded_while_the_keepalive_is_off() {
  GatedGapTracker t;
  RxGap g{};
  const int64_t last = 5000000;
  TEST_ASSERT_FALSE(t.step(false, last + 600000, last, g));
  TEST_ASSERT_FALSE(t.step(false, last + 3000000, last, g));
  TEST_ASSERT_FALSE(t.step(false, last + 3100000, last + 3050000, g));
  TEST_ASSERT_FALSE(t.inner.inGap);
  // Keepalive on: a real gap is reported again.
  TEST_ASSERT_FALSE(t.step(true, last + 3800000, last + 3050000, g));
  TEST_ASSERT_TRUE(t.step(true, last + 5000000, last + 4900000, g));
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
  RUN_TEST(test_stamp_survives_the_32_bit_wrap);
  RUN_TEST(test_gap_across_the_wrap_has_its_real_length);
  RUN_TEST(test_no_gap_is_recorded_while_the_keepalive_is_off);
  return UNITY_END();
}
