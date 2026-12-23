#include "pump.h"
#include "config.h"

static const uint8_t PUMP_LEDC_CH = 0;   // LEDC channel (Arduino core 2.x API)
static int s_percent = 0;

void pumpInit() {
  ledcSetup(PUMP_LEDC_CH, PUMP_PWM_HZ, PUMP_PWM_BITS);
  ledcAttachPin(PUMP_PIN, PUMP_LEDC_CH);
  pumpSetPercent(0);
}

void pumpSetPercent(int percent) {
  s_percent = constrain(percent, 0, 100);
  const uint32_t maxDuty = (1UL << PUMP_PWM_BITS) - 1;
  ledcWrite(PUMP_LEDC_CH, (uint32_t)s_percent * maxDuty / 100);
  Serial.printf("pump: %d %%\n", s_percent);
}

int pumpGetPercent() {
  return s_percent;
}
