#include "motor.h"
#include "config.h"
#include "driver/gpio.h"

// Step/DIR driver with the motor holding position at all times (no ENA pin used),
// so an emergency stop never lets a vertical load drop.
//
// Position is counted in steps from the bottom switch (0 mm = level 1). After boot the
// position is unknown, so the motor must be homed (h) before any move is accepted.

static_assert(LEVEL_3_MM <= MAX_TRAVEL_MM, "MAX_TRAVEL_MM must be at least the level 3 height");

static const float STEPS_PER_MM = (STEPS_PER_REV * MICROSTEPS) / LEAD_SCREW_MM;
static const long  MAX_STEPS    = (long)(MAX_TRAVEL_MM * STEPS_PER_MM);
static const float LEVEL_MM[3]  = {LEVEL_1_MM, LEVEL_2_MM, LEVEL_3_MM};

enum HomeState : uint8_t { HOME_NONE, HOME_RUNNING, HOME_OK, HOME_FAILED };

static volatile long s_pos    = 0;       // steps above the bottom switch
static volatile long s_target = 0;
static volatile bool s_moving = false;
static volatile bool s_estop  = false;
static volatile HomeState s_home = HOME_NONE;

// Level sequence (runs in loop() via motorService, not in the motor task)
static bool seqActive = false;
static volatile bool seqDwelling = false;   // read by the motor task, written from loop()
static int seqIdx = 0;
static unsigned long seqDwellStart = 0;
static const int SEQ_ORDER[] = {0, 1, 2, 0};   // level indexes: 1 -> 2 -> 3 -> back to 1
static const int SEQ_LEN = 4;

// Limit switch read. Must read the pressed level 3 times in a row (0.5 ms apart) so that
// switch bounce does not stop the motor. Released switches return after one read.
static bool limitHit(uint8_t pin) {
  for (int i = 0; i < 3; i++) {
    if (digitalRead(pin) != ENDSTOP_PRESSED_LEVEL) return false;
    delayMicroseconds(500);
  }
  return true;
}
static bool topLimit()    { return limitHit(ENDSTOP_TOP_PIN); }
static bool bottomLimit() { return limitHit(ENDSTOP_BOTTOM_PIN); }

// ---- step generator (hardware timer interrupt) ----
// The timer fires every STEP_TICK_US. Step pulses are generated here, so the RTOS tick and
// the HTTP calls in loop() cannot slow them down. The motor task only sets the direction,
// the speed and the run flag.
static const uint32_t STEP_TICK_US = 20;
static hw_timer_t *stepTimer = nullptr;
static volatile bool     s_run = false;        // generate steps
static volatile int      s_dirOut = 0;         // direction of the current move (+1 / -1)
static volatile uint32_t s_periodTicks = 20;   // ticks between steps
static volatile uint32_t s_tickCount = 0;
static volatile bool     s_pulseHigh = false;  // STEP is high for one tick

void IRAM_ATTR onStepTimer() {
  if (s_pulseHigh) {                           // end of the step pulse (20 us wide)
    gpio_set_level((gpio_num_t)STEP_PIN, 0);
    s_pulseHigh = false;
    return;
  }
  if (!s_run) { s_tickCount = 0; return; }
  if (++s_tickCount < s_periodTicks) return;
  s_tickCount = 0;
  gpio_set_level((gpio_num_t)STEP_PIN, 1);
  s_pulseHigh = true;
  s_pos += s_dirOut;
}

// Driver enable. Disabled only when idle at the bottom switch (camera rests on the coupler).
static bool drvEnabled = true;
static void setDriver(bool en) {
  if (en == drvEnabled) return;
  digitalWrite(ENA_PIN, en ? ENA_ENABLE_LEVEL : !ENA_ENABLE_LEVEL);
  drvEnabled = en;
}

// Runs on its own task. Limits, homing and speed profile. Checks every 1 ms.
static void motorTask(void *) {
  static_assert(MOTOR_RUN_STEP_US % STEP_TICK_US == 0 && MOTOR_START_STEP_US % STEP_TICK_US == 0,
                "step times must be multiples of STEP_TICK_US");
  bool wasRunning = false;
  long moveStart = 0;
  for (;;) {
    // Homing: step down until the bottom switch closes. That point is 0 mm.
    if (s_home == HOME_RUNNING) {
      if (s_estop) {
        s_home = HOME_FAILED;
      } else if (bottomLimit()) {
        s_pos = 0;
        s_target = 0;
        s_home = HOME_OK;
      } else if (s_pos <= 0) {
        s_home = HOME_FAILED;          // travelled the full range without finding the switch
      }
    }

    long diff = s_target - s_pos;
    int dir = (diff > 0) - (diff < 0);

    bool blocked = s_estop ||
                   (dir > 0 && (topLimit() || s_pos >= MAX_STEPS)) ||
                   (dir < 0 && (bottomLimit() || s_pos <= 0));

    if (blocked || dir == 0) {
      s_run = false;                    // no more steps
      s_moving = false;
      s_target = s_pos;                 // stop here
      wasRunning = false;
      // Move finished: cut the coil current so the motor doesn't draw holding power between moves.
      // Kept on while the level sequence dwells, so the camera stays still for its shot.
      // The driver is re-enabled automatically when the next move starts.
      if (!s_estop && s_home == HOME_OK && !seqDwelling) setDriver(false);
      vTaskDelay(pdMS_TO_TICKS(10));
      continue;
    }

    if (!drvEnabled) {                  // leaving the bottom: re-enable and let the driver settle
      setDriver(true);
      vTaskDelay(pdMS_TO_TICKS(5));
      continue;
    }

    if (!wasRunning) {                  // new move: remember where it started
      moveStart = s_pos;
      wasRunning = true;
    }

    if (dir != s_dirOut) {              // direction change: only ever happens while stopped
      s_run = false;
      digitalWrite(DIR_PIN, dir > 0 ? MOTOR_UP_DIR : !MOTOR_UP_DIR);
      delayMicroseconds(20);            // driver needs DIR set up before the first step
      s_dirOut = dir;
    }

    // Speed profile: linear ramp from MOTOR_START_STEP_US to MOTOR_RUN_STEP_US at both ends.
    // k = steps already done or still to go, whichever is smaller.
    long done = labs(s_pos - moveStart);
    long left = labs(s_target - s_pos);
    long k = (done < left) ? done : left;
    uint32_t periodUs = MOTOR_RUN_STEP_US;
    if (k < MOTOR_RAMP_STEPS) {
      periodUs = MOTOR_RUN_STEP_US +
                 (MOTOR_START_STEP_US - MOTOR_RUN_STEP_US) * (uint32_t)(MOTOR_RAMP_STEPS - k) / MOTOR_RAMP_STEPS;
    }
    s_periodTicks = periodUs / STEP_TICK_US;

    s_moving = true;
    s_run = true;
    vTaskDelay(pdMS_TO_TICKS(1));
  }
}

void motorInit() {
  pinMode(STEP_PIN, OUTPUT);
  pinMode(DIR_PIN, OUTPUT);
  digitalWrite(STEP_PIN, LOW);
  digitalWrite(DIR_PIN, LOW);
  pinMode(ENDSTOP_TOP_PIN, INPUT_PULLUP);
  pinMode(ENDSTOP_BOTTOM_PIN, INPUT_PULLUP);
  pinMode(ESTOP_PIN, INPUT_PULLUP);
  // Start with the driver DISABLED. Enabling it at boot held the coils energised until homing finished,
  // so a reboot before homing drew holding current all the time. The motor task enables it when a move starts.
  pinMode(ENA_PIN, OUTPUT);
  digitalWrite(ENA_PIN, !ENA_ENABLE_LEVEL);
  drvEnabled = false;

  // 1 MHz timer (80 MHz / 80), alarm every STEP_TICK_US
  stepTimer = timerBegin(0, 80, true);
  timerAttachInterrupt(stepTimer, &onStepTimer, true);
  timerAlarmWrite(stepTimer, STEP_TICK_US, true);
  timerAlarmEnable(stepTimer);

  xTaskCreatePinnedToCore(motorTask, "motor", 4096, nullptr, 2, nullptr, 1);
}

// Starts a move to an absolute step position. Refused when not homed, already moving or e-stopped.
static bool startMoveTo(long target) {
  if (s_home != HOME_OK || s_moving || s_estop) return false;
  if (target < 0) target = 0;
  if (target > MAX_STEPS) target = MAX_STEPS;
  s_target = target;
  s_moving = true;
  return true;
}

static bool goToMm(float mm) {
  if (mm < 0) mm = 0;
  if (mm > MAX_TRAVEL_MM) mm = MAX_TRAVEL_MM;
  return startMoveTo((long)(mm * STEPS_PER_MM + 0.5f));
}

bool motorRequestMove(float deltaMm) {
  return startMoveTo(s_pos + (long)(deltaMm * STEPS_PER_MM));
}

bool motorGoToLevel(int level) {
  if (level < 1 || level > 3 || seqActive) return false;
  return goToMm(LEVEL_MM[level - 1]);
}

bool motorHome() {
  if (s_home == HOME_RUNNING || s_moving || s_estop) return false;
  seqActive = false;
  s_pos = MAX_STEPS;                    // position unknown: assume the top and count down to the switch
  s_target = 0;
  s_home = HOME_RUNNING;
  s_moving = true;
  return true;
}

void motorStartSequence() {
  if (seqActive) return;
  if (s_home != HOME_OK) {
    Serial.println("sequence: home first (press h)");
    return;
  }
  seqActive = true;
  seqDwelling = false;
  seqIdx = 0;
  if (goToMm(LEVEL_MM[SEQ_ORDER[seqIdx]])) {
    Serial.println("sequence: started, level 1 -> 2 -> 3 -> 1");
  } else {
    seqActive = false;
    Serial.println("sequence: could not start (moving or e-stop)");
  }
}

// Called from loop(). Advances the level sequence and reports homing results once.
void motorService() {
  static HomeState lastHome = HOME_NONE;
  HomeState h = s_home;
  if (h != lastHome) {
    lastHome = h;
    if (h == HOME_OK)          Serial.println("home: OK, bottom switch = 0 mm (level 1)");
    else if (h == HOME_FAILED) Serial.println("home: FAILED (bottom switch not found, or stopped / e-stop)");
  }

  if (!seqActive || s_moving) return;

  if (seqDwelling) {
    if (millis() - seqDwellStart < LEVEL_DWELL_MS) return;
    seqDwelling = false;
    seqIdx++;
    if (seqIdx >= SEQ_LEN) {
      seqActive = false;
      Serial.println("sequence: done");
      return;
    }
    Serial.printf("sequence: moving to level %d\n", SEQ_ORDER[seqIdx] + 1);
    if (!goToMm(LEVEL_MM[SEQ_ORDER[seqIdx]])) {
      seqActive = false;
      Serial.println("sequence: aborted (could not start move)");
    }
    return;
  }

  // The move has ended. Make sure it reached the level and was not stopped by an endstop.
  int lvl = SEQ_ORDER[seqIdx];
  if (fabs(motorPositionMm() - LEVEL_MM[lvl]) > 1.0f) {
    seqActive = false;
    Serial.printf("sequence: ABORTED at %.1f mm, level %d not reached (endstop or e-stop)\n",
                  motorPositionMm(), lvl + 1);
    return;
  }
  seqDwelling = true;
  seqDwellStart = millis();
  Serial.printf("sequence: at level %d, waiting %lu s\n", lvl + 1, LEVEL_DWELL_MS / 1000UL);
}

void motorStop() {
  seqActive = false;
  seqDwelling = false;
  if (s_home == HOME_RUNNING) s_home = HOME_FAILED;
  s_run = false;                        // stop the step generator first
  s_target = s_pos;
  s_moving = false;
}

void motorSetEstop(bool on) {
  s_estop = on;
  if (on) motorStop();
}

void motorSetZeroHere() {
  if (s_moving) return;
  s_pos = 0;
  s_target = 0;
  s_home = HOME_OK;
}

bool  motorIsHomed()           { return s_home == HOME_OK; }
bool  motorIsSequenceRunning() { return seqActive; }
float motorPositionMm()        { return s_pos / STEPS_PER_MM; }

int motorLevel() {
  if (s_moving || s_home != HOME_OK) return 0;
  float p = motorPositionMm();
  for (int i = 0; i < 3; i++) {
    if (fabs(p - LEVEL_MM[i]) <= LEVEL_TOL_MM) return i + 1;
  }
  return 0;
}
bool  motorIsMoving()          { return s_moving; }
