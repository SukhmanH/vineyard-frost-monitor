// Host-side regression tests for the load-bearing humidity math. The wet-bulb
// number decides sprinklers, so it gets pinned against reference values here
// rather than trusted to stay correct through future edits.
#include <unity.h>
#include "psychrometrics.h"

void setUp() {}
void tearDown() {}

void test_svp_at_zero_is_the_magnus_constant() {
  TEST_ASSERT_FLOAT_WITHIN(0.001f, 6.1094f, saturation_vapor_pressure_hpa(0.0f));
}

void test_dew_point_anchors_and_known_values() {
  // RH = 100 is analytic: gamma = ln(1) + bT/(c+T) collapses to Td = T
  TEST_ASSERT_FLOAT_WITHIN(0.01f, 15.7f, dew_point_magnus_c(15.7f, 100.0f));
  TEST_ASSERT_FLOAT_WITHIN(0.3f, 9.26f, dew_point_magnus_c(20.0f, 50.0f));
  TEST_ASSERT_FLOAT_WITHIN(0.1f, -1.44f, dew_point_magnus_c(0.0f, 90.0f));
}

void test_station_pressure_standard_atmosphere() {
  TEST_ASSERT_FLOAT_WITHIN(0.5f, 1013.25f, station_pressure_hpa(0.0f));
  TEST_ASSERT_FLOAT_WITHIN(1.0f, 966.1f, station_pressure_hpa(400.0f));
  TEST_ASSERT_TRUE(station_pressure_hpa(800.0f) < station_pressure_hpa(400.0f));
}

// The PROJECT.md frost-night table, at 400 m station pressure. These four rows
// are the product's core claim: air reads safe, wet bulb does not.
void test_wet_bulb_frost_night_table() {
  const float p = station_pressure_hpa(400.0f);
  TEST_ASSERT_FLOAT_WITHIN(0.35f, -3.6f, wet_bulb_psychrometric_c(0.0f, 40.0f, p));
  TEST_ASSERT_FLOAT_WITHIN(0.35f, -2.3f, wet_bulb_psychrometric_c(0.0f, 60.0f, p));
  TEST_ASSERT_FLOAT_WITHIN(0.35f, -1.2f, wet_bulb_psychrometric_c(0.0f, 80.0f, p));
  TEST_ASSERT_FLOAT_WITHIN(0.35f, -2.2f, wet_bulb_psychrometric_c(3.0f, 25.0f, p));
}

void test_wet_bulb_saturation_and_bracket() {
  const float p = station_pressure_hpa(400.0f);
  TEST_ASSERT_FLOAT_WITHIN(0.01f, 5.0f, wet_bulb_psychrometric_c(5.0f, 100.0f, p));

  // Td <= Tw <= T across the whole operating envelope
  for (float t = -10.0f; t <= 35.0f; t += 5.0f) {
    for (float rh = 10.0f; rh <= 100.0f; rh += 15.0f) {
      float tw = wet_bulb_psychrometric_c(t, rh, p);
      TEST_ASSERT_TRUE(tw <= t + 0.02f);
      TEST_ASSERT_TRUE(tw >= dew_point_magnus_c(t, rh) - 0.02f);
    }
  }
}

int main() {
  UNITY_BEGIN();
  RUN_TEST(test_svp_at_zero_is_the_magnus_constant);
  RUN_TEST(test_dew_point_anchors_and_known_values);
  RUN_TEST(test_station_pressure_standard_atmosphere);
  RUN_TEST(test_wet_bulb_frost_night_table);
  RUN_TEST(test_wet_bulb_saturation_and_bracket);
  return UNITY_END();
}
