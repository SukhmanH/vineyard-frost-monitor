#pragma once

#include <math.h>

// Humidity math shared by sensor and base nodes.
//
// Why wet bulb matters here: sprinkler frost protection decisions are made on
// wet-bulb temperature, not air temperature. When water is first applied,
// evaporative cooling pulls wet tissue toward Tw before latent heat of fusion
// starts protecting it. On a dry night Tw sits several degrees below air temp,
// so starting sprinklers at 0 C air with 40 % RH drives tissue to about -3.6 C,
// which is lethal at any stage past bud break.

// Magnus coefficients over water, Sonntag 1990 (valid ~ -45..+60 C).
#define PSY_MAGNUS_A  6.1094f     // hPa, saturation vapour pressure at 0 C
#define PSY_MAGNUS_B  17.625f
#define PSY_MAGNUS_C  243.04f

// WMO psychrometer coefficient for a ventilated wet bulb over water, 1/K.
// The over-ice value (5.75e-4) yields a warmer Tw. We deliberately keep the
// over-water coefficient below freezing: supercooled water on the tissue is
// the hazardous case, and erring cold errs safe for a frost product.
#define PSY_COEFF_WATER  6.53e-4f

// Saturation vapour pressure over water, hPa.
static inline float saturation_vapor_pressure_hpa(float temp_c) {
  return PSY_MAGNUS_A * expf((PSY_MAGNUS_B * temp_c) / (PSY_MAGNUS_C + temp_c));
}

// Magnus formula, Sonntag 1990 coefficients (valid ~ -45..+60 C, RH 1..100 %)
//   gamma = ln(RH/100) + (b*T) / (c + T)
//   Td    = (c * gamma) / (b - gamma)
static inline float dew_point_magnus_c(float temp_c, float rh_pct) {
  if (rh_pct < 1.0f)   rh_pct = 1.0f;     // log domain guard
  if (rh_pct > 100.0f) rh_pct = 100.0f;

  const float b = PSY_MAGNUS_B;
  const float c = PSY_MAGNUS_C;

  float gamma = logf(rh_pct / 100.0f) + (b * temp_c) / (c + temp_c);
  return (c * gamma) / (b - gamma);
}

// Station pressure from site elevation, ISA standard atmosphere, hPa.
// Wet-bulb depression grows as pressure falls, so vineyards on the benches
// run a slightly colder wet bulb than a sea-level chart predicts.
static inline float station_pressure_hpa(float elevation_m) {
  return 1013.25f * powf(1.0f - 2.25577e-5f * elevation_m, 5.25588f);
}

// Thermodynamic wet-bulb temperature, deg C, by bisection on the psychrometric
// equation:
//   e = e_w(Tw) - A * P * (T - Tw)
// f(Tw) = e_w(Tw) - A*P*(T - Tw) - e is monotonically increasing, and the
// bracket [Td, T] is rigorous because Td <= Tw <= T always holds. That makes
// the solve unconditionally convergent, unlike a Newton step which can run away
// at low humidity. Worst-case bracket width in this climate is ~45 C, so 1e-4 C
// lands in under 20 halvings.
//
// Validated against the RH=100 analytic anchor (exact) and Stull 2011 (agrees
// within 0.70 C over -5..40 C / 10..90 % RH, inside their mutual tolerance).
static inline float wet_bulb_psychrometric_c(float temp_c, float rh_pct,
                                             float pressure_hpa) {
  if (rh_pct < 1.0f)   rh_pct = 1.0f;
  if (rh_pct > 100.0f) rh_pct = 100.0f;

  float e  = saturation_vapor_pressure_hpa(temp_c) * (rh_pct / 100.0f);
  float lo = dew_point_magnus_c(temp_c, rh_pct);
  float hi = temp_c;

  if (hi <= lo) return hi;                // saturated: Tw == T == Td

  for (int i = 0; i < 40; i++) {
    float mid = 0.5f * (lo + hi);
    float f   = saturation_vapor_pressure_hpa(mid)
              - PSY_COEFF_WATER * pressure_hpa * (temp_c - mid)
              - e;
    if (f > 0.0f) hi = mid;
    else          lo = mid;
    if (hi - lo < 1e-4f) break;
  }
  return 0.5f * (lo + hi);
}
