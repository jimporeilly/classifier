/*
  Hexapod - Manual Leg Control (Stage 1)
  ---------------------------------------
  Arduino Mega 2560 R3 -> 6x TMC2209 -> 6x NEMA14 hip steppers
                        -> 3x L298N   -> 6x linear actuators (leg extend/retract)

  PURPOSE
    Serial-commanded manual control for a "manual control" panel in your
    Jetson classifier app's GUI. Each hip leg toggles between two mechanical-
    stop positions (a "back" stop and a "forward" stop) separated by
    TRAVEL_DEGREES, using ABSOLUTE positioning (moveTo) so repeated button
    presses can't drift past the real stop over time.
    Each linear actuator is simple on/off extend/retract via an L298N H-bridge
    with ENA/ENB jumpered high (no PWM speed control needed).

  LIBRARY REQUIRED
    AccelStepper (Arduino IDE: Sketch > Include Library > Manage Libraries > "AccelStepper" by Mike McCauley)

  STEPPER PIN PLAN (13 of 54 Mega digital pins)
    Leg 0: STEP 22  DIR 23
    Leg 1: STEP 25  DIR 26
    Leg 2: STEP 28  DIR 29
    Leg 3: STEP 31  DIR 32
    Leg 4: STEP 34  DIR 35
    Leg 5: STEP 37  DIR 38
    Shared EN (all 6 TMC2209 EN pins tied together): pin 39

  ACTUATOR PIN PLAN (12 pins, 3x L298N boards, 2 actuators per board)
    Board 1: Actuator 0 IN1 40 IN2 41   Actuator 1 IN3 42 IN4 43
    Board 2: Actuator 2 IN1 44 IN2 45   Actuator 3 IN3 46 IN4 47
    Board 3: Actuator 4 IN1 48 IN2 49   Actuator 5 IN3 50 IN4 51
    ENA/ENB on all 3 boards are jumpered HIGH in hardware - not driven by the Mega.

  TMC2209 NOTES (please verify against your wiring before powering steppers)
    - All 6 EN pins are wired together in hardware and driven by ONE Mega
      pin (39). EN is active LOW, so pin 39 LOW enables all 6 drivers at
      once, and HIGH disables all 6 at once - there's no per-leg enable.
    - Motors start DISABLED (pin 39 HIGH) on power-up/reset, specifically to
      avoid continuous holding current heating the motors when idle. Send
      "ON" to enable before any F/B move commands will do anything, and
      "OFF" to de-energize again once you're done moving.
    - This sketch assumes standalone (non-UART) mode, microstepping set by
      the driver's MS1/MS2 pins (hardware-tied, not driven by the Mega here).
      MICROSTEPS below MUST match however you've wired MS1/MS2.
    - Vref trim pots must already be set for 0.5A/phase before you send any
      move commands - this sketch does not touch current limiting.

  L298N NOTES
    - IN1=HIGH,IN2=LOW extends; IN1=LOW,IN2=HIGH retracts; both LOW coasts/stops.
      (Swap the EXTEND/RETRACT logic below if your wiring runs the other way.)
    - SAFETY CUTOFF: any actuator that's been running (extend or retract)
      longer than MAX_ACTUATOR_ON_MS is automatically stopped and a warning
      is printed over serial. This is a hard ceiling on a single continuous
      run, not full duty-cycle accounting - you still need to leave the
      actuator idle between moves from the GUI side to respect the overall
      10% duty cycle. Tune MAX_ACTUATOR_ON_MS to comfortably cover a real
      full-travel move plus a small margin, once you've timed one by hand.

  SERIAL PROTOCOL (9600 baud, newline-terminated ASCII)
    ON          enable all 6 stepper drivers (must send before F/B will move)
    OFF         disable all 6 stepper drivers (de-energize, motors free-spin)
    F<leg>      move leg <0-5> to the FORWARD stop     e.g. "F0"
    B<leg>      move leg <0-5> to the BACK stop         e.g. "B0"
    FA          move ALL legs to forward stop
    BA          move ALL legs to back stop
    E<act>      extend actuator <0-5>                   e.g. "E0"
    R<act>      retract actuator <0-5>                  e.g. "R0"
    S<act>      stop (coast) actuator <0-5>              e.g. "S0"
    EA / RA / SA  extend / retract / stop ALL actuators
    BATT?       print latest battery bus voltage on demand
    ?           print current state of all legs and actuators

  Steppers start DISABLED at power-up (see EN note above). Actuators are
  unaffected by ON/OFF - they only respond to their own E/R/S commands.

  BATTERY MONITORING (INA219 on I2C: SDA=20, SCL=21)
    - INA219's shunt is limited to ~3.2A - the full 6-stepper draw (~4A @ 12V
      you measured) exceeds that, so the shunt is wired into a small, low-
      draw branch (e.g. the logic supply) instead of the main power path.
    - Bus-voltage reading is unaffected by which branch the shunt sits in -
      it reads voltage relative to GND, so it still reflects true pack
      voltage as long as V+ ties directly to the battery rail.
    - This sketch does NOT decide navigation/return-to-base - it only
      streams "BATT:<volts>" over serial every ~2s so the Jetson can make
      that call. It DOES auto-disable steppers at BATTERY_CRITICAL_VOLTAGE
      as a hardware-level safety net, independent of what the Jetson does.
    - Thresholds below are conventional 3S LiPo starting points, NOT tuned
      to your actual pack's sag under load - watch real BATT: readings
      during normal operation and adjust.

  This is intentionally minimal - sequencing/gait logic comes later, per plan.
*/

#include <AccelStepper.h>
#include <Wire.h>
#include <Adafruit_INA219.h>

Adafruit_INA219 ina219;

// ---------- USER-TUNABLE CONSTANTS ----------
const int NUM_LEGS = 6;

const int STEP_PIN[NUM_LEGS] = {22, 25, 28, 31, 34, 37};
const int DIR_PIN[NUM_LEGS]  = {23, 26, 29, 32, 35, 38};
const int ENABLE_PIN = 39; // shared EN line for all 6 TMC2209 drivers (active LOW)

const int NUM_ACTUATORS = 6;

// IN1/IN2 pair per actuator (paired IN3/IN4 on the physical L298N board maps
// to the next actuator index - see pin table in header comment above)
const int ACT_PIN_A[NUM_ACTUATORS] = {40, 42, 44, 46, 48, 50}; // IN1/IN3
const int ACT_PIN_B[NUM_ACTUATORS] = {41, 43, 45, 47, 49, 51}; // IN2/IN4

const float STEPS_PER_REV = 200.0;   // NEMA14 1.8 deg/step, full-step count
const float MICROSTEPS    = 8.0;     // MUST match your TMC2209 MS1/MS2 wiring
const float TRAVEL_DEGREES = 40.0;   // your requested swing between stops

const float STEPS_PER_DEGREE = (STEPS_PER_REV * MICROSTEPS) / 360.0;
const long  TRAVEL_STEPS = (long)(TRAVEL_DEGREES * STEPS_PER_DEGREE + 0.5);

// Very conservative first-power-up test profile - if a leg still buzzes/
// holds without turning at these values, it's not a speed/accel stall,
// it's wiring (miswired coil pair), Vref, or a mechanical bind. Raise
// once you've confirmed smooth motion and no stalling at 0.5A/phase.
const float MAX_SPEED     = 100.0;  // steps/sec
const float ACCELERATION  = 80.0;   // steps/sec^2

// Hard safety ceiling on a single continuous actuator run (ms). Auto-stops
// the actuator if a command is left running (e.g. stuck GUI button, dropped
// stop message) past this duration. Time a real full-travel move by hand
// and set this a bit above it.
const unsigned long MAX_ACTUATOR_ON_MS = 3000;

// 3S LiPo starting points - NOT yet tuned to this pack's real sag under
// load. Watch actual BATT: readings during normal operation and adjust.
const float BATTERY_WARN_VOLTAGE     = 10.8; // ~3.60V/cell - Jetson should plan return-to-base
const float BATTERY_CRITICAL_VOLTAGE = 9.9;  // ~3.30V/cell - hard cutoff, protect the pack
const unsigned long BATTERY_REPORT_INTERVAL_MS = 2000;

// ---------- STATE ----------
AccelStepper legs[NUM_LEGS] = {
  AccelStepper(AccelStepper::DRIVER, STEP_PIN[0], DIR_PIN[0]),
  AccelStepper(AccelStepper::DRIVER, STEP_PIN[1], DIR_PIN[1]),
  AccelStepper(AccelStepper::DRIVER, STEP_PIN[2], DIR_PIN[2]),
  AccelStepper(AccelStepper::DRIVER, STEP_PIN[3], DIR_PIN[3]),
  AccelStepper(AccelStepper::DRIVER, STEP_PIN[4], DIR_PIN[4]),
  AccelStepper(AccelStepper::DRIVER, STEP_PIN[5], DIR_PIN[5]),
};

enum LegTarget { LEG_BACK = 0, LEG_FORWARD = 1 };
LegTarget legTarget[NUM_LEGS]; // last commanded position
bool motorsEnabled = false;  // steppers start disabled to avoid idle heating

float lastBatteryVoltage = -1.0;         // most recent reading, -1 = not yet read
unsigned long lastBatteryReportTime = 0;
bool batteryCriticalTripped = false;     // latches once tripped; clears only on reset
bool ina219Ok = false;

// 0 = stopped, 1 = extending, -1 = retracting
int actuatorState[NUM_ACTUATORS];
unsigned long actuatorStartTime[NUM_ACTUATORS]; // millis() when current move began

String inputLine = "";

// ---------- SETUP ----------
void setup() {
  Serial.begin(9600);

  pinMode(ENABLE_PIN, OUTPUT);
  digitalWrite(ENABLE_PIN, HIGH); // start DISABLED (active LOW) - avoid idle heating

  Wire.begin();
  ina219Ok = ina219.begin();
  if (!ina219Ok) {
    Serial.println(F("ERR: INA219 not detected on I2C - battery monitoring disabled"));
  }

  for (int i = 0; i < NUM_LEGS; i++) {
    legs[i].setMaxSpeed(MAX_SPEED);
    legs[i].setAcceleration(ACCELERATION);
    legs[i].setCurrentPosition(0); // treat startup position as the "back" stop
    legTarget[i] = LEG_BACK;
  }

  for (int i = 0; i < NUM_ACTUATORS; i++) {
    pinMode(ACT_PIN_A[i], OUTPUT);
    pinMode(ACT_PIN_B[i], OUTPUT);
    digitalWrite(ACT_PIN_A[i], LOW);
    digitalWrite(ACT_PIN_B[i], LOW); // start stopped/coasting
    actuatorState[i] = 0;
    actuatorStartTime[i] = 0;
  }

  Serial.println(F("Hexapod manual leg control ready."));
  Serial.println(F("Steppers DISABLED at startup - send 'ON' to enable."));
  Serial.print(F("Steps per 40deg travel: "));
  Serial.println(TRAVEL_STEPS);
  Serial.println(F("Commands: ON OFF  F<leg> B<leg> FA BA  E<act> R<act> S<act> EA RA SA  BATT?  ?"));
  Serial.print(F("Actuator safety cutoff (ms): "));
  Serial.println(MAX_ACTUATOR_ON_MS);
  if (ina219Ok) {
    Serial.println(F("Battery monitoring active - streaming BATT: every 2s"));
  }
}

// ---------- LOOP ----------
void loop() {
  readSerialCommands();
  checkActuatorTimeouts();
  checkBattery();

  for (int i = 0; i < NUM_LEGS; i++) {
    legs[i].run(); // non-blocking; must be called continuously for smooth motion
  }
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
    digitalWrite(ENABLE_PIN, LOW); // active LOW - enable all 6 drivers
    Serial.println(F("Steppers ENABLED"));
    return;
  }
  if (cmd.equalsIgnoreCase("OFF")) {
    motorsEnabled = false;
    digitalWrite(ENABLE_PIN, HIGH); // disable all 6 drivers
    Serial.println(F("Steppers DISABLED"));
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
    case 'E':
      extendActuator(index);
      break;
    case 'R':
      retractActuator(index);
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

// ---------- MOTION HELPERS ----------
// Hip legs are strictly two-position: BACK is absolute step 0, FORWARD is
// absolute step TRAVEL_STEPS. moveTo() is absolute, so repeated presses of
// the same button are a no-op instead of drifting past the real stop.
void moveLeg(int i, LegTarget target) {
  if (!motorsEnabled) {
    Serial.println(F("WARN: steppers disabled, send 'ON' first"));
    return;
  }
  legs[i].moveTo(target == LEG_FORWARD ? TRAVEL_STEPS : 0);
  legTarget[i] = target;
}

void moveLegToForward(int i) { moveLeg(i, LEG_FORWARD); }
void moveLegToBack(int i)    { moveLeg(i, LEG_BACK); }

// ---------- ACTUATOR HELPERS ----------
void extendActuator(int i) {
  digitalWrite(ACT_PIN_A[i], HIGH);
  digitalWrite(ACT_PIN_B[i], LOW);
  actuatorState[i] = 1;
  actuatorStartTime[i] = millis();
}

void retractActuator(int i) {
  digitalWrite(ACT_PIN_A[i], LOW);
  digitalWrite(ACT_PIN_B[i], HIGH);
  actuatorState[i] = -1;
  actuatorStartTime[i] = millis();
}

void stopActuator(int i) {
  digitalWrite(ACT_PIN_A[i], LOW);
  digitalWrite(ACT_PIN_B[i], LOW);
  actuatorState[i] = 0;
}

void checkActuatorTimeouts() {
  unsigned long now = millis();
  for (int i = 0; i < NUM_ACTUATORS; i++) {
    if (actuatorState[i] != 0 && (now - actuatorStartTime[i]) >= MAX_ACTUATOR_ON_MS) {
      stopActuator(i);
      Serial.print(F("SAFETY: actuator "));
      Serial.print(i);
      Serial.println(F(" auto-stopped (exceeded MAX_ACTUATOR_ON_MS)"));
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
    digitalWrite(ENABLE_PIN, HIGH); // force steppers off - protect the pack
    Serial.println(F("SAFETY: battery critical - steppers force-disabled. Reset required to clear."));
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
  Serial.print(F("Steppers: "));
  Serial.println(motorsEnabled ? F("ENABLED") : F("DISABLED"));

  if (ina219Ok) {
    Serial.print(F("Battery: "));
    Serial.print(lastBatteryVoltage, 2);
    Serial.println(F("V"));
  } else {
    Serial.println(F("Battery: sensor not available"));
  }

  for (int i = 0; i < NUM_LEGS; i++) {
    Serial.print(F("Leg "));
    Serial.print(i);
    Serial.print(F(": target="));
    switch (legTarget[i]) {
      case LEG_FORWARD: Serial.print(F("FORWARD")); break;
      default:          Serial.print(F("BACK"));    break;
    }
    Serial.print(F(", pos="));
    Serial.println(legs[i].currentPosition());
  }

  for (int i = 0; i < NUM_ACTUATORS; i++) {
    Serial.print(F("Actuator "));
    Serial.print(i);
    Serial.print(F(": "));
    if (actuatorState[i] == 1) Serial.println(F("EXTENDING"));
    else if (actuatorState[i] == -1) Serial.println(F("RETRACTING"));
    else Serial.println(F("STOPPED"));
  }
}
