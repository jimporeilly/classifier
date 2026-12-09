/*
  Hexapod - Manual Leg Control (Stage 1)
  ---------------------------------------
  Arduino Mega 2560 R3 -> 6x L298N -> 6x hip linear actuators (leg F/B)
                        -> 3x L298N -> 6x linear actuators (leg extend/retract)

  HARDWARE CHANGE: hips were originally 6x TMC2209 + NEMA14 steppers. They
  were rewired to L298N-driven linear actuators (same kind of H-bridge
  on/off control as the extend/retract actuators below), so this file no
  longer uses AccelStepper/STEP-DIR for hips - hip F/B is now a timed
  polarity drive with the same safety-cutoff pattern as the actuators.

  PURPOSE
    Serial-commanded manual control for a "manual control" panel in your
    Jetson classifier app's GUI. Each hip leg drives toward a "back" or
    "forward" mechanical stop via H-bridge polarity, same idea as the
    extend/retract actuators: drive until you release/hit the stop, with
    a safety timer auto-stopping a stuck-on command.
    Each linear actuator (hip or leg-extend) is simple on/off via an L298N
    H-bridge with ENA/ENB jumpered high (no PWM speed control needed).

  HIP PIN PLAN (12 pins, 6x L298N boards or channels, 1 hip actuator each)
    Hip 0: IN1 22  IN2 23
    Hip 1: IN1 24  IN2 25
    Hip 2: IN1 26  IN2 27
    Hip 3: IN1 28  IN2 29
    Hip 4: IN1 30  IN2 31
    Hip 5: IN1 32  IN2 33
    ENA/ENB assumed jumpered HIGH in hardware, same as the leg actuators.

  LEG-EXTEND ACTUATOR PIN PLAN (12 pins, 3x L298N boards, 2 actuators per board)
    Board 1: Actuator 0 IN1 40 IN2 41   Actuator 1 IN3 42 IN4 43
    Board 2: Actuator 2 IN1 44 IN2 45   Actuator 3 IN3 46 IN4 47
    Board 3: Actuator 4 IN1 48 IN2 49   Actuator 5 IN3 50 IN4 51
    ENA/ENB on all 3 boards are jumpered HIGH in hardware - not driven by the Mega.

  L298N NOTES (applies to both hip and leg-extend actuators)
    - IN1=HIGH,IN2=LOW drives FORWARD/EXTEND; IN1=LOW,IN2=HIGH drives
      BACK/RETRACT; both LOW coasts/stops.
      (Swap the FORWARD/BACK or EXTEND/RETRACT logic below if your wiring
      runs the other way.)
    - SAFETY CUTOFF: any hip or actuator that's been running longer than its
      MAX_*_ON_MS is automatically stopped and a warning is printed over
      serial. This is a hard ceiling on a single continuous run, not full
      duty-cycle accounting - you still need to leave it idle between moves
      from the GUI side to respect the overall 10% duty cycle. Tune the
      MAX_*_ON_MS constants to comfortably cover a real full-travel move
      plus a small margin, once you've timed one by hand. Start conservative
      (short) and raise it once you've confirmed a full-travel move
      completes without tripping the cutoff early.

  SERIAL PROTOCOL (9600 baud, newline-terminated ASCII)
    ON          arm hip + actuator moves (must send before F/B/E/R will move)
    OFF         disarm - stops honoring F/B/E/R until ON is sent again
    F<leg>      drive hip <0-5> FORWARD (until cutoff or stop)  e.g. "F0"
    B<leg>      drive hip <0-5> BACK (until cutoff or stop)      e.g. "B0"
    FA          drive ALL hips forward
    BA          drive ALL hips back
    H<leg>      timed half-travel ("mid") move for hip <0-5> (~HALF_HIP_ON_MS,
                auto-stops on the Mega itself). Direction is INFERRED from
                the last F/B sent for that leg (assumes it ran to completion
                - no position sensor exists). Refuses with ERR if that leg's
                position is unknown (never driven since power-up, or already
                sitting at a previous mid position - send F or B first).
    K<leg>      stop hip <0-5> immediately (coast), clearing its assumed
                position to unknown - e.g. for a host-timed custom-duration
                retract/extend where the host decides when to stop rather
                than using H<leg>'s fixed per-leg mid duration. e.g. "K0"
    E<act>      extend actuator <0-5>                   e.g. "E0"
    R<act>      retract actuator <0-5>                  e.g. "R0"
    M<act>      timed half-travel ("mid") move for actuator <0-5>
                (~HALF_ACTUATOR_ON_MS). Same inferred-direction caveat as
                H<leg> above, based on the last E/R sent for that actuator.
    S<act>      stop (coast) actuator <0-5>              e.g. "S0"
    EA / RA / SA  extend / retract / stop ALL actuators
    BATT?       print latest battery bus voltage on demand
    ?           print current state of all hips and actuators

  Hips and actuators both start un-armed at power-up - send "ON" first.
  There is no per-hip "stop" command yet (mirroring the original two-stop
  design); a hip move ends either at MAX_HIP_ON_MS/HALF_HIP_ON_MS or by
  driving the opposite direction. Add an S<leg>-style command if you need to
  abort a hip move early from the GUI.

  POSITION INFERENCE CAVEAT (H<leg> and M<act>): there is no position sensor
  anywhere in this system. H<leg>/M<act> assume the leg/actuator is sitting
  at whichever stop the LAST F/B or E/R command for that index was driving
  toward, and that the move was left running long enough to actually get
  there. If you switch direction before the previous move finishes, that
  assumption is wrong and a subsequent mid move will not land at the true
  midpoint. When in doubt, drive fully to a stop first.

  BATTERY MONITORING (INA219 on I2C: SDA=20, SCL=21)
    - INA219's shunt is limited to ~3.2A, so the shunt is wired into a
      small, low-draw branch (e.g. the logic supply) instead of the main
      power path.
    - Bus-voltage reading is unaffected by which branch the shunt sits in -
      it reads voltage relative to GND, so it still reflects true pack
      voltage as long as V+ ties directly to the battery rail.
    - This sketch does NOT decide navigation/return-to-base - it only
      streams "BATT:<volts>" over serial every ~2s so the Jetson can make
      that call. It DOES auto-disarm hip/actuator moves at
      BATTERY_CRITICAL_VOLTAGE as a hardware-level safety net, independent
      of what the Jetson does.
    - Thresholds below are conventional 3S LiPo starting points, NOT tuned
      to your actual pack's sag under load - watch real BATT: readings
      during normal operation and adjust.

  This is intentionally minimal - sequencing/gait logic comes later, per plan.
*/

#include <Wire.h>
#include <Adafruit_INA219.h>

Adafruit_INA219 ina219;

// ---------- USER-TUNABLE CONSTANTS ----------
const int NUM_LEGS = 6;

// IN1/IN2 pair per hip actuator - see HIP PIN PLAN above.
// Hips 1 and 5 have A/B swapped relative to the physical pin table: on-rig
// testing of the startup homing sequence (2026-09-02) showed FORWARD/BACK
// reversed on those two only (motor leads or IN1/IN2 wired backwards on
// those two L298N channels vs. the other four). Swapping which Mega pin is
// "A" vs "B" here corrects it in software without re-wiring the boards.
const int HIP_PIN_A[NUM_LEGS] = {22, 25, 26, 28, 30, 33};
const int HIP_PIN_B[NUM_LEGS] = {23, 24, 27, 29, 31, 32};

const int NUM_ACTUATORS = 6;

// IN1/IN2 pair per actuator (paired IN3/IN4 on the physical L298N board maps
// to the next actuator index - see pin table in header comment above)
const int ACT_PIN_A[NUM_ACTUATORS] = {40, 42, 44, 46, 48, 50}; // IN1/IN3
const int ACT_PIN_B[NUM_ACTUATORS] = {41, 43, 45, 47, 49, 51}; // IN2/IN4

// Hard safety ceiling on a single continuous hip run (ms). Auto-stops a hip
// if a command is left running (e.g. stuck GUI button, dropped stop
// message, or driving against the mechanical stop) past this duration.
// Measured full-travel time is ~2000ms; this adds ~500ms margin so a normal
// move isn't cut off mid-stroke.
const unsigned long MAX_HIP_ON_MS = 2500;

// Timed half-travel ("mid") move: drives ~half of the ~2000ms measured
// full-travel time, then auto-stops via the same timeout mechanism as
// MAX_HIP_ON_MS below (not a separate stop command sent from the host - see
// H<leg>). Direction is inferred from the last F/B command sent for that
// leg (see hipLastDir) - there is no position sensor, so this assumes the
// last F/B move was left running long enough to actually reach its stop.
// Decreased 10% from 1000 on 2026-09-04 at user request.
const unsigned long HALF_HIP_ON_MS = 900;

// Per-leg override for the above: hips 4 and 5 were landing too far past
// mid ("too far extended") with the shared HALF_HIP_ON_MS duration, so
// their mid move is cut 20% shorter (900 -> 720) at user request on
// 2026-09-08. Legs without an entry here just reuse HALF_HIP_ON_MS.
const unsigned long HALF_HIP_ON_MS_PER_LEG[NUM_LEGS] = {
  HALF_HIP_ON_MS, HALF_HIP_ON_MS, HALF_HIP_ON_MS, HALF_HIP_ON_MS,
  720, 720
};

// Same idea as HALF_HIP_ON_MS, for the leg-extend actuators (M<act>).
// Measured full-travel time ~2500ms (hand-timed 2026-09-01). Decreased 10%
// from 1250 on 2026-09-04 at user request.
const unsigned long HALF_ACTUATOR_ON_MS = 1125;

// Hard safety ceiling on a single continuous actuator run (ms). Same idea
// as MAX_HIP_ON_MS, for the separate leg-extend actuators. Also doubles as
// the drive duration for a full E/R move (no limit switches), so this is
// how long the motor runs, not just a cutoff. Deliberately asymmetric
// per-direction (retract now well above the hand-measured ~2500ms
// full-travel time - see hexapod-startup-routine-status memory for the
// tuning history and a flagged concern about running against the
// mechanical end-stop). If your wiring's EXTEND/RETRACT polarity is
// swapped (see L298N NOTES above), these two apply to the opposite
// physical motion.
const unsigned long MAX_ACTUATOR_EXTEND_ON_MS = 2500;
const unsigned long MAX_ACTUATOR_RETRACT_ON_MS = 2500;

// 3S LiPo starting points - NOT yet tuned to this pack's real sag under
// load. Watch actual BATT: readings during normal operation and adjust.
const float BATTERY_WARN_VOLTAGE     = 10.8; // ~3.60V/cell - Jetson should plan return-to-base
const float BATTERY_CRITICAL_VOLTAGE = 9.9;  // ~3.30V/cell - hard cutoff, protect the pack
const unsigned long BATTERY_REPORT_INTERVAL_MS = 2000;

// ---------- STATE ----------
// 0 = stopped, 1 = driving forward, -1 = driving back
int hipState[NUM_LEGS];
unsigned long hipStartTime[NUM_LEGS]; // millis() when current move began
unsigned long hipMoveLimitMs[NUM_LEGS]; // cutoff for the CURRENT move: MAX_HIP_ON_MS
                                         // for normal F/B, HALF_HIP_ON_MS for H<leg>
bool hipIsHalfMove[NUM_LEGS];           // true while the current move is a timed
                                         // half-travel move (for status/log wording only)

// Inferred position, NOT sensor-verified: 0 = unknown (never driven, or last
// move was itself a mid move), 1 = assumed at FORWARD stop (last command was
// F and presumably ran to completion), -1 = assumed at BACK stop (last
// command was B). H<leg> refuses to run while this is 0. Cleared back to 0
// when a mid move completes, since the leg is then at neither stop.
int hipLastDir[NUM_LEGS];

bool motorsEnabled = false;  // hips/actuators start un-armed; send "ON" to arm

float lastBatteryVoltage = -1.0;         // most recent reading, -1 = not yet read
unsigned long lastBatteryReportTime = 0;
bool batteryCriticalTripped = false;     // latches once tripped; clears only on reset
bool ina219Ok = false;

// 0 = stopped, 1 = extending, -1 = retracting
int actuatorState[NUM_ACTUATORS];
unsigned long actuatorStartTime[NUM_ACTUATORS]; // millis() when current move began
unsigned long actuatorMoveLimitMs[NUM_ACTUATORS]; // cutoff for CURRENT move: MAX_ACTUATOR_EXTEND_ON_MS
                                                   // or MAX_ACTUATOR_RETRACT_ON_MS for normal E/R,
                                                   // HALF_ACTUATOR_ON_MS for M<act>
bool actuatorIsHalfMove[NUM_ACTUATORS];           // true while current move is a timed mid move

// Inferred position, NOT sensor-verified - same caveat as hipLastDir above.
// 0 = unknown, 1 = assumed EXTENDED, -1 = assumed RETRACTED.
int actuatorLastDir[NUM_ACTUATORS];

String inputLine = "";

// ---------- SETUP ----------
void setup() {
  Serial.begin(9600);

  Wire.begin();
  ina219Ok = ina219.begin();
  if (!ina219Ok) {
    Serial.println(F("ERR: INA219 not detected on I2C - battery monitoring disabled"));
  }

  for (int i = 0; i < NUM_LEGS; i++) {
    pinMode(HIP_PIN_A[i], OUTPUT);
    pinMode(HIP_PIN_B[i], OUTPUT);
    digitalWrite(HIP_PIN_A[i], LOW);
    digitalWrite(HIP_PIN_B[i], LOW); // start stopped/coasting
    hipState[i] = 0;
    hipStartTime[i] = 0;
    hipMoveLimitMs[i] = MAX_HIP_ON_MS;
    hipIsHalfMove[i] = false;
    hipLastDir[i] = 0; // unknown at power-up - H<leg> refuses until F/B sent
  }

  for (int i = 0; i < NUM_ACTUATORS; i++) {
    pinMode(ACT_PIN_A[i], OUTPUT);
    pinMode(ACT_PIN_B[i], OUTPUT);
    digitalWrite(ACT_PIN_A[i], LOW);
    digitalWrite(ACT_PIN_B[i], LOW); // start stopped/coasting
    actuatorState[i] = 0;
    actuatorStartTime[i] = 0;
    actuatorMoveLimitMs[i] = MAX_ACTUATOR_RETRACT_ON_MS; // arbitrary - unused until actuatorState != 0
    actuatorIsHalfMove[i] = false;
    actuatorLastDir[i] = 0; // unknown at power-up - M<act> refuses until E/R sent
  }

  Serial.println(F("Hexapod manual leg control ready."));
  Serial.println(F("Hips/actuators DISARMED at startup - send 'ON' to arm."));
  Serial.println(F("Commands: ON OFF  F<leg> B<leg> H<leg> K<leg> FA BA  E<act> R<act> M<act> S<act> EA RA SA  BATT?  ?"));
  Serial.print(F("Hip safety cutoff (ms): "));
  Serial.println(MAX_HIP_ON_MS);
  Serial.print(F("Actuator extend safety cutoff (ms): "));
  Serial.println(MAX_ACTUATOR_EXTEND_ON_MS);
  Serial.print(F("Actuator retract safety cutoff (ms): "));
  Serial.println(MAX_ACTUATOR_RETRACT_ON_MS);
  if (ina219Ok) {
    Serial.println(F("Battery monitoring active - streaming BATT: every 2s"));
  }
}

// ---------- LOOP ----------
void loop() {
  readSerialCommands();
  checkHipTimeouts();
  checkActuatorTimeouts();
  checkBattery();
}

// ---------- SERIAL PARSING ----------
void readSerialCommands() {
  while (Serial.available() > 0) {
    char c = Serial.read();
    if (c == '\n' || c == '\r') {
      if (inputLine.length() > 0) {
        handleCommand(inputLine);
        inputLine = "";
      }
    } else {
      inputLine += c;
    }
  }
}

void handleCommand(String cmd) {
  cmd.trim();

  if (cmd.equalsIgnoreCase("ON")) {
    motorsEnabled = true;
    Serial.println(F("Hips/actuators ARMED"));
    return;
  }
  if (cmd.equalsIgnoreCase("OFF")) {
    motorsEnabled = false;
    for (int i = 0; i < NUM_LEGS; i++) stopHip(i);
    Serial.println(F("Hips/actuators DISARMED"));
    return;
  }
  if (cmd.equalsIgnoreCase("BATT?")) {
    printBatteryVoltage();
    return;
  }

  if (cmd == "?") {
    printStatus();
    return;
  }

  if (cmd.length() < 2) {
    Serial.println(F("ERR: command too short"));
    return;
  }

  char action = cmd.charAt(0);
  String target = cmd.substring(1);

  if (target == "A") {
    for (int i = 0; i < NUM_LEGS; i++) dispatch(action, i);
    return;
  }

  int index = target.toInt();
  bool validIndex = (target.length() > 0 && target.charAt(0) >= '0' && target.charAt(0) <= '9'
                      && index >= 0 && index < NUM_LEGS); // NUM_LEGS == NUM_ACTUATORS == 6

  if (!validIndex) {
    Serial.print(F("ERR: bad index in '"));
    Serial.print(cmd);
    Serial.println(F("'"));
    return;
  }

  dispatch(action, index);
}

void dispatch(char action, int index) {
  switch (action) {
    case 'F':
      moveLegToForward(index);
      break;
    case 'B':
      moveLegToBack(index);
      break;
    case 'H':
      moveLegToMid(index);
      break;
    case 'K':
      stopHipCommanded(index);
      break;
    case 'E':
      extendActuator(index);
      break;
    case 'R':
      retractActuator(index);
      break;
    case 'M':
      moveActuatorToMid(index);
      break;
    case 'S':
      stopActuator(index);
      break;
    default:
      Serial.print(F("ERR: unknown action '"));
      Serial.print(action);
      Serial.println(F("'"));
  }
}

// ---------- HIP HELPERS ----------
// Hips are now L298N-driven linear actuators, same control style as the
// leg-extend actuators below: drive a polarity until MAX_HIP_ON_MS trips
// or the opposite direction is commanded. No absolute position feedback.
void moveLegToForward(int i) {
  if (!motorsEnabled) {
    Serial.println(F("WARN: hips/actuators disarmed, send 'ON' first"));
    return;
  }
  digitalWrite(HIP_PIN_A[i], HIGH);
  digitalWrite(HIP_PIN_B[i], LOW);
  hipState[i] = 1;
  hipStartTime[i] = millis();
  hipMoveLimitMs[i] = MAX_HIP_ON_MS;
  hipIsHalfMove[i] = false;
  hipLastDir[i] = 1; // assumed forward stop once this run completes
}

void moveLegToBack(int i) {
  if (!motorsEnabled) {
    Serial.println(F("WARN: hips/actuators disarmed, send 'ON' first"));
    return;
  }
  digitalWrite(HIP_PIN_A[i], LOW);
  digitalWrite(HIP_PIN_B[i], HIGH);
  hipState[i] = -1;
  hipStartTime[i] = millis();
  hipMoveLimitMs[i] = MAX_HIP_ON_MS;
  hipIsHalfMove[i] = false;
  hipLastDir[i] = -1; // assumed back stop once this run completes
}

// Timed half-travel ("mid") move. Direction is inferred from hipLastDir -
// the last F/B command sent for this leg, assumed to have run to
// completion (no position sensor exists to verify this). Refuses to run if
// that's unknown (never driven, or already sitting at a previous mid
// position - see checkHipTimeouts). The Mega owns the timing (auto-stops
// via the same mechanism as MAX_HIP_ON_MS), so it stops on schedule even if
// the Jetson GUI never sends a follow-up stop.
void moveLegToMid(int i) {
  if (!motorsEnabled) {
    Serial.println(F("WARN: hips/actuators disarmed, send 'ON' first"));
    return;
  }
  if (hipLastDir[i] == 0) {
    Serial.print(F("ERR: hip "));
    Serial.print(i);
    Serial.println(F(" position unknown - drive fully forward or back first"));
    return;
  }
  if (hipLastDir[i] == 1) {
    // assumed at forward stop -> drive back toward mid
    digitalWrite(HIP_PIN_A[i], LOW);
    digitalWrite(HIP_PIN_B[i], HIGH);
    hipState[i] = -1;
  } else {
    // assumed at back stop -> drive forward toward mid
    digitalWrite(HIP_PIN_A[i], HIGH);
    digitalWrite(HIP_PIN_B[i], LOW);
    hipState[i] = 1;
  }
  hipStartTime[i] = millis();
  hipMoveLimitMs[i] = HALF_HIP_ON_MS_PER_LEG[i];
  hipIsHalfMove[i] = true;
}

void stopHip(int i) {
  digitalWrite(HIP_PIN_A[i], LOW);
  digitalWrite(HIP_PIN_B[i], LOW);
  hipState[i] = 0;
}

// Host-commanded early stop (K<leg>) for a custom-duration drive the host is
// timing itself (e.g. a longer-than-HALF_HIP_ON_MS_PER_LEG retract) rather
// than using H<leg>'s fixed per-leg mid duration. Since the host chose an
// arbitrary stop point, this is NOT a known stop or the table's mid point -
// clear hipLastDir so a later H<leg> refuses until F/B re-establishes a
// known position, same as a normal half-move completing.
void stopHipCommanded(int i) {
  stopHip(i);
  hipIsHalfMove[i] = false;
  hipLastDir[i] = 0;
  Serial.print(F("OK: hip "));
  Serial.print(i);
  Serial.println(F(" stopped (commanded)"));
}

void checkHipTimeouts() {
  unsigned long now = millis();
  for (int i = 0; i < NUM_LEGS; i++) {
    if (hipState[i] != 0 && (now - hipStartTime[i]) >= hipMoveLimitMs[i]) {
      bool wasHalfMove = hipIsHalfMove[i];
      stopHip(i);
      hipIsHalfMove[i] = false;
      if (wasHalfMove) {
        hipLastDir[i] = 0; // now at mid, not a known stop - H<leg> needs F/B again
        Serial.print(F("HALF: hip "));
        Serial.print(i);
        Serial.println(F(" stopped at half-travel"));
      } else {
        Serial.print(F("SAFETY: hip "));
        Serial.print(i);
        Serial.println(F(" auto-stopped (exceeded MAX_HIP_ON_MS)"));
      }
    }
  }
}

// ---------- ACTUATOR HELPERS ----------
void extendActuator(int i) {
  if (!motorsEnabled) {
    Serial.println(F("WARN: hips/actuators disarmed, send 'ON' first"));
    return;
  }
  digitalWrite(ACT_PIN_A[i], HIGH);
  digitalWrite(ACT_PIN_B[i], LOW);
  actuatorState[i] = 1;
  actuatorStartTime[i] = millis();
  actuatorMoveLimitMs[i] = MAX_ACTUATOR_EXTEND_ON_MS;
  actuatorIsHalfMove[i] = false;
  actuatorLastDir[i] = 1; // assumed extended once this run completes
}

void retractActuator(int i) {
  if (!motorsEnabled) {
    Serial.println(F("WARN: hips/actuators disarmed, send 'ON' first"));
    return;
  }
  digitalWrite(ACT_PIN_A[i], LOW);
  digitalWrite(ACT_PIN_B[i], HIGH);
  actuatorState[i] = -1;
  actuatorStartTime[i] = millis();
  actuatorMoveLimitMs[i] = MAX_ACTUATOR_RETRACT_ON_MS;
  actuatorIsHalfMove[i] = false;
  actuatorLastDir[i] = -1; // assumed retracted once this run completes
}

// Timed half-travel ("mid") move for a leg-extend actuator. Same inferred-
// direction/no-position-sensor caveat as moveLegToMid() above - see
// actuatorLastDir.
void moveActuatorToMid(int i) {
  if (!motorsEnabled) {
    Serial.println(F("WARN: hips/actuators disarmed, send 'ON' first"));
    return;
  }
  if (actuatorLastDir[i] == 0) {
    Serial.print(F("ERR: actuator "));
    Serial.print(i);
    Serial.println(F(" position unknown - drive fully extended or retracted first"));
    return;
  }
  if (actuatorLastDir[i] == 1) {
    // assumed extended -> retract toward mid
    digitalWrite(ACT_PIN_A[i], LOW);
    digitalWrite(ACT_PIN_B[i], HIGH);
    actuatorState[i] = -1;
  } else {
    // assumed retracted -> extend toward mid
    digitalWrite(ACT_PIN_A[i], HIGH);
    digitalWrite(ACT_PIN_B[i], LOW);
    actuatorState[i] = 1;
  }
  actuatorStartTime[i] = millis();
  actuatorMoveLimitMs[i] = HALF_ACTUATOR_ON_MS;
  actuatorIsHalfMove[i] = true;
}

void stopActuator(int i) {
  digitalWrite(ACT_PIN_A[i], LOW);
  digitalWrite(ACT_PIN_B[i], LOW);
  actuatorState[i] = 0;
}

void checkActuatorTimeouts() {
  unsigned long now = millis();
  for (int i = 0; i < NUM_ACTUATORS; i++) {
    if (actuatorState[i] != 0 && (now - actuatorStartTime[i]) >= actuatorMoveLimitMs[i]) {
      bool wasHalfMove = actuatorIsHalfMove[i];
      stopActuator(i);
      actuatorIsHalfMove[i] = false;
      if (wasHalfMove) {
        actuatorLastDir[i] = 0; // now at mid - M<act> needs E/R again
        Serial.print(F("HALF: actuator "));
        Serial.print(i);
        Serial.println(F(" stopped at half-travel"));
      } else {
        Serial.print(F("SAFETY: actuator "));
        Serial.print(i);
        Serial.println(F(" auto-stopped (exceeded MAX_ACTUATOR_EXTEND/RETRACT_ON_MS)"));
      }
    }
  }
}

// ---------- BATTERY MONITORING ----------
void checkBattery() {
  if (!ina219Ok) return;

  unsigned long now = millis();
  if (now - lastBatteryReportTime < BATTERY_REPORT_INTERVAL_MS) return;
  lastBatteryReportTime = now;

  lastBatteryVoltage = ina219.getBusVoltage_V();

  Serial.print(F("BATT:"));
  Serial.println(lastBatteryVoltage, 2);

  if (lastBatteryVoltage <= BATTERY_WARN_VOLTAGE && lastBatteryVoltage > BATTERY_CRITICAL_VOLTAGE) {
    Serial.println(F("BATT_WARN: approaching low battery - Jetson should plan return-to-base"));
  }

  if (lastBatteryVoltage > 0 && lastBatteryVoltage <= BATTERY_CRITICAL_VOLTAGE && !batteryCriticalTripped) {
    batteryCriticalTripped = true;
    motorsEnabled = false;
    for (int i = 0; i < NUM_LEGS; i++) stopHip(i);
    for (int i = 0; i < NUM_ACTUATORS; i++) stopActuator(i);
    Serial.println(F("SAFETY: battery critical - hips/actuators force-disarmed. Reset required to clear."));
  }
}

void printBatteryVoltage() {
  if (!ina219Ok) {
    Serial.println(F("ERR: INA219 not available"));
    return;
  }
  Serial.print(F("BATT:"));
  Serial.println(lastBatteryVoltage, 2);
}

// ---------- STATUS ----------
void printStatus() {
  Serial.print(F("Hips/actuators: "));
  Serial.println(motorsEnabled ? F("ARMED") : F("DISARMED"));

  if (ina219Ok) {
    Serial.print(F("Battery: "));
    Serial.print(lastBatteryVoltage, 2);
    Serial.println(F("V"));
  } else {
    Serial.println(F("Battery: sensor not available"));
  }

  for (int i = 0; i < NUM_LEGS; i++) {
    Serial.print(F("Hip "));
    Serial.print(i);
    Serial.print(F(": "));
    if (hipState[i] == 1) Serial.print(F("FORWARD"));
    else if (hipState[i] == -1) Serial.print(F("BACK"));
    else Serial.print(F("STOPPED"));
    Serial.print(F(" (assumed pos: "));
    if (hipLastDir[i] == 1) Serial.print(F("forward stop"));
    else if (hipLastDir[i] == -1) Serial.print(F("back stop"));
    else Serial.print(F("unknown"));
    Serial.println(F(")"));
  }

  for (int i = 0; i < NUM_ACTUATORS; i++) {
    Serial.print(F("Actuator "));
    Serial.print(i);
    Serial.print(F(": "));
    if (actuatorState[i] == 1) Serial.print(F("EXTENDING"));
    else if (actuatorState[i] == -1) Serial.print(F("RETRACTING"));
    else Serial.print(F("STOPPED"));
    Serial.print(F(" (assumed pos: "));
    if (actuatorLastDir[i] == 1) Serial.print(F("extended"));
    else if (actuatorLastDir[i] == -1) Serial.print(F("retracted"));
    else Serial.print(F("unknown"));
    Serial.println(F(")"));
  }
}
