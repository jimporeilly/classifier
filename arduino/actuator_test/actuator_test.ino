/*
  Actuator Test - Minimal, No Library Dependencies
  -------------------------------------------------
  Standalone diagnostic sketch. Nothing but pinMode/digitalWrite and serial
  parsing - no AccelStepper, no INA219, no command-timeout logic. Flash this
  ALONE (it replaces mega_stepper_controller.ino on the Mega while testing -
  re-flash the real sketch afterward) to prove or disprove that the L298N
  actuator control code itself is the problem.

  Uses the exact same pin numbers as mega_stepper_controller.ino so a result
  here transfers directly.

  SERIAL MONITOR (9600 baud, newline ending "Both NL & CR" or "Newline")
    E<n>   extend actuator n (0-5)   e.g. "E0"
    R<n>   retract actuator n (0-5)  e.g. "R0"
    S<n>   stop/coast actuator n     e.g. "S0"
    EA / RA / SA   extend / retract / stop ALL actuators
*/

const int NUM_ACTUATORS = 6;
const int ACT_PIN_A[NUM_ACTUATORS] = {40, 42, 44, 46, 48, 50}; // IN1/IN3
const int ACT_PIN_B[NUM_ACTUATORS] = {41, 43, 45, 47, 49, 51}; // IN2/IN4

String inputLine = "";

void extendActuator(int i) {
  digitalWrite(ACT_PIN_A[i], HIGH);
  digitalWrite(ACT_PIN_B[i], LOW);
  Serial.print(F("Actuator "));
  Serial.print(i);
  Serial.print(F(": pin "));
  Serial.print(ACT_PIN_A[i]);
  Serial.print(F(" -> HIGH, pin "));
  Serial.print(ACT_PIN_B[i]);
  Serial.println(F(" -> LOW (EXTEND)"));
}

void retractActuator(int i) {
  digitalWrite(ACT_PIN_A[i], LOW);
  digitalWrite(ACT_PIN_B[i], HIGH);
  Serial.print(F("Actuator "));
  Serial.print(i);
  Serial.print(F(": pin "));
  Serial.print(ACT_PIN_A[i]);
  Serial.print(F(" -> LOW, pin "));
  Serial.print(ACT_PIN_B[i]);
  Serial.println(F(" -> HIGH (RETRACT)"));
}

void stopActuator(int i) {
  digitalWrite(ACT_PIN_A[i], LOW);
  digitalWrite(ACT_PIN_B[i], LOW);
  Serial.print(F("Actuator "));
  Serial.print(i);
  Serial.println(F(": STOP (both LOW)"));
}

void setup() {
  Serial.begin(9600);
  for (int i = 0; i < NUM_ACTUATORS; i++) {
    pinMode(ACT_PIN_A[i], OUTPUT);
    pinMode(ACT_PIN_B[i], OUTPUT);
    digitalWrite(ACT_PIN_A[i], LOW);
    digitalWrite(ACT_PIN_B[i], LOW);
  }
  Serial.println(F("Actuator test ready. Commands: E<n> R<n> S<n> EA RA SA (n=0-5)"));
}

void handleCommand(String cmd) {
  cmd.trim();
  if (cmd.length() < 2) {
    Serial.println(F("ERR: command too short"));
    return;
  }

  char action = cmd.charAt(0);
  String target = cmd.substring(1);

  if (target == "A") {
    for (int i = 0; i < NUM_ACTUATORS; i++) {
      if (action == 'E') extendActuator(i);
      else if (action == 'R') retractActuator(i);
      else if (action == 'S') stopActuator(i);
    }
    return;
  }

  int index = target.toInt();
  bool validIndex = (target.length() > 0 && target.charAt(0) >= '0' && target.charAt(0) <= '9'
                      && index >= 0 && index < NUM_ACTUATORS);
  if (!validIndex) {
    Serial.print(F("ERR: bad index in '"));
    Serial.print(cmd);
    Serial.println(F("'"));
    return;
  }

  if (action == 'E') extendActuator(index);
  else if (action == 'R') retractActuator(index);
  else if (action == 'S') stopActuator(index);
  else {
    Serial.print(F("ERR: unknown action '"));
    Serial.print(action);
    Serial.println(F("'"));
  }
}

void loop() {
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
