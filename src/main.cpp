#include <Arduino.h>
#include <A4988.h>

#define DIR_PIN D0
#define STEP_PIN D1
#define ENABLE_PIN D6
#define SLEEP_PIN D2
#define RESET_PIN D3
#define MS1_PIN D8
#define MS2_PIN D9
#define MS3_PIN D10

#define MOTOR_STEPS 200
#define MICROSTEPS 4

A4988 stepper(MOTOR_STEPS, DIR_PIN, STEP_PIN, ENABLE_PIN, MS1_PIN, MS2_PIN, MS3_PIN);

void setup() {
  pinMode(SLEEP_PIN, OUTPUT);
  pinMode(RESET_PIN, OUTPUT);
  digitalWrite(SLEEP_PIN, HIGH);
  digitalWrite(RESET_PIN, HIGH);

  stepper.begin(200);
  stepper.setMicrostep(MICROSTEPS);
  stepper.setEnableActiveState(LOW);
  stepper.enable();
}

void loop() {
  stepper.rotate(360);
}