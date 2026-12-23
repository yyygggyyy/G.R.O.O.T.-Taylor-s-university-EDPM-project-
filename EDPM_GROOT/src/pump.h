#pragma once
#include <Arduino.h>

// Water pump on the LR7843 MOSFET (PUMP_PIN). Speed is set with PWM duty, 0-100 %.
void pumpInit();              // starts with the pump off
void pumpSetPercent(int p);   // clamped to 0-100, prints the new value
int  pumpGetPercent();
