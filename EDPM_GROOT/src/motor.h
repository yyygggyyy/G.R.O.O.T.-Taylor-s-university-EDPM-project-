#pragma once
#include <Arduino.h>

void  motorInit();
bool  motorRequestMove(float deltaMm);   // relative move (up +, down -). false = refused (not homed, moving, e-stop)
void  motorStop();                       // cancel the move and any level sequence, keep holding position
void  motorSetEstop(bool on);            // emergency stop: stops motion until released
void  motorSetZeroHere();                // current position becomes 0 mm (level 1) and counts as homed
bool  motorHome();                       // go down to the bottom switch; that point becomes 0 mm
bool  motorGoToLevel(int level);         // level 1..3 -> LEVEL_n_MM. false = refused
void  motorStartSequence();              // visit level 1 -> 2 -> 3 -> 1, dwelling at each level
void  motorService();                    // call from loop(): sequence bookkeeping and homing messages
bool  motorIsHomed();
bool  motorIsSequenceRunning();
float motorPositionMm();
int   motorLevel();                      // 1, 2 or 3 when at that level; 0 = base / between levels / moving / not homed
bool  motorIsMoving();
