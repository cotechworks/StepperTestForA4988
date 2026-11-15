#include <Arduino.h>
#include <A4988.h>
#include <ctype.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <pico/mutex.h>

#define DIR_PIN D0
#define STEP_PIN D1
#define ENABLE_PIN D6
#define SLEEP_PIN D2
#define RESET_PIN D3
#define MS1_PIN D8
#define MS2_PIN D9
#define MS3_PIN D10

// The library exposes motor_steps only to derived classes.
class ConfigurableA4988 : public A4988 {
public:
  using A4988::A4988;
  void setMotorSteps(short steps) { motor_steps = steps; }
};

short motorSteps = 400;
short microsteps = 8;
float speed = 60;
ConfigurableA4988 stepper(motorSteps, DIR_PIN, STEP_PIN, ENABLE_PIN, MS1_PIN, MS2_PIN, MS3_PIN);

enum class InputState { MotorSteps, Microsteps, Speed, Starting, Running, Stopping };
InputState inputState = InputState::MotorSteps;
char line[64];
size_t lineLength = 0;
bool overflow = false;
bool previousCR = false;
bool connected = false;

// Only core 1 accesses stepper. Transfer commands and settings under a mutex.
auto_init_mutex(commandMutex);
enum class MotorCommand { None, Start, Stop };
struct MotorRequest {
  MotorCommand command = MotorCommand::None;
  short steps = 400;
  short microsteps = 8;
  float rpm = 60;
  uint32_t id = 0;
};
MotorRequest motorRequest;
uint32_t completedRequestId = 0;
uint32_t pendingRequestId = 0; // Core 0 only.

void requestMotor(MotorCommand command) {
  mutex_enter_blocking(&commandMutex);
  motorRequest = {command, motorSteps, microsteps, speed, ++pendingRequestId};
  mutex_exit(&commandMutex);
}

void prompt() {
  switch (inputState) {
    case InputState::MotorSteps:
      Serial.print("MOTOR_STEPS (1..32767) ["); Serial.print(motorSteps); break;
    case InputState::Microsteps:
      Serial.print("MICROSTEPS (1,2,4,8,16) ["); Serial.print(microsteps); break;
    case InputState::Speed:
      Serial.print("speed RPM (0.1..300) ["); Serial.print(speed); break;
    default: return;
  }
  Serial.println("]: enter value, or Enter to keep");
}

void startConfiguration() {
  inputState = InputState::Stopping;
  requestMotor(MotorCommand::Stop);
  Serial.println("Stopping motor...");
}

void checkMotorReply() {
  if (inputState != InputState::Starting && inputState != InputState::Stopping) return;
  mutex_enter_blocking(&commandMutex);
  bool completed = completedRequestId == pendingRequestId;
  mutex_exit(&commandMutex);
  if (!completed) return;
  if (inputState == InputState::Stopping) {
    inputState = InputState::MotorSteps;
    Serial.println("Motor stopped. Configure parameters.");
    prompt();
  } else {
    inputState = InputState::Running;
    Serial.print("Running: MOTOR_STEPS="); Serial.print(motorSteps);
    Serial.print(", MICROSTEPS="); Serial.print(microsteps);
    Serial.print(", speed="); Serial.print(speed); Serial.println(" RPM");
    Serial.println("Send config to stop and configure.");
  }
}

void handleLine() {
  line[lineLength] = '\0';
  char *value = line;
  while (isspace(static_cast<unsigned char>(*value))) ++value;
  char *tail = value + strlen(value);
  while (tail > value && isspace(static_cast<unsigned char>(tail[-1]))) *--tail = '\0';

  if (inputState == InputState::Starting || inputState == InputState::Stopping) {
    Serial.println("Waiting for motor. Try again after completion.");
    return;
  }

  if (inputState == InputState::Running) {
    if (strcmp(value, "config") == 0) startConfiguration();
    else Serial.println("Send config to stop and configure.");
    return;
  }

  char *end = nullptr;
  double number = *value ? strtod(value, &end) : 0;
  bool valid = !*value || (end != value && *end == '\0' && isfinite(number));
  if (valid && *value) {
    switch (inputState) {
      case InputState::MotorSteps:
        valid = number >= 1 && number <= 32767 && floor(number) == number;
        if (valid) motorSteps = static_cast<short>(number);
        break;
      case InputState::Microsteps:
        valid = number == 1 || number == 2 || number == 4 || number == 8 || number == 16;
        if (valid) microsteps = static_cast<short>(number);
        break;
      case InputState::Speed:
        valid = number >= 0.1 && number <= 300;
        if (valid) speed = static_cast<float>(number);
        break;
      default: break;
    }
  }
  if (!valid) {
    Serial.println("Invalid value.");
    prompt();
    return;
  }
  if (inputState == InputState::MotorSteps) inputState = InputState::Microsteps;
  else if (inputState == InputState::Microsteps) inputState = InputState::Speed;
  else {
    // Reject combinations that demand impractically short STEP periods.
    if (60000000.0 / motorSteps / microsteps / speed < 4.0) {
      Serial.println("STEP period must be >= 4 us. Enter a lower speed.");
      prompt();
      return;
    }
    inputState = InputState::Starting;
    requestMotor(MotorCommand::Start);
    Serial.println("Starting motor...");
  }
  prompt();
}

void readSerial() {
  while (Serial.available()) {
    char c = static_cast<char>(Serial.read());
    if (c == '\n' && previousCR) { previousCR = false; continue; }
    previousCR = c == '\r';
    if (c == '\r' || c == '\n') {
      Serial.println();
      if (overflow) { Serial.println("Input too long. Try again."); prompt(); }
      else handleLine();
      lineLength = 0;
      overflow = false;
    } else if (c == '\b' || c == 0x7f) {
      if (!overflow && lineLength > 0) {
        --lineLength;
        Serial.print("\b \b");
      }
    } else if (!overflow) {
      Serial.write(c);
      if (lineLength < sizeof(line) - 1) line[lineLength++] = c;
      else overflow = true;
    }
  }
}

void setup() {
  Serial.begin(115200);
}

void setup1() {
  pinMode(SLEEP_PIN, OUTPUT);
  pinMode(RESET_PIN, OUTPUT);
  digitalWrite(SLEEP_PIN, HIGH);
  digitalWrite(RESET_PIN, HIGH);

  stepper.begin(60);
  stepper.setMicrostep(8);
  stepper.setEnableActiveState(LOW);
  stepper.enable();
  // Keep the motor disabled until the serial configuration is complete.
  stepper.disable();
}

void loop() {
  checkMotorReply();
  if (Serial && !connected) {
    connected = true;
    Serial.println("Motor parameter setup (USB serial, 115200 baud)");
    if (inputState == InputState::Running) Serial.println("Send \"config\" to stop and configure.");
    else if (inputState == InputState::Starting || inputState == InputState::Stopping)
      Serial.println("Waiting for motor...");
    else prompt();
  } else if (!Serial) connected = false;
  readSerial();
}

void loop1() {
  static bool running = false;
  MotorRequest request;
  mutex_enter_blocking(&commandMutex);
  request = motorRequest;
  motorRequest.command = MotorCommand::None;
  mutex_exit(&commandMutex);

  if (request.command != MotorCommand::None) {
    stepper.stop();
    stepper.disable();
    running = false;
    if (request.command == MotorCommand::Start) {
      stepper.setMotorSteps(request.steps);
      stepper.begin(request.rpm);
      stepper.setMicrostep(request.microsteps);
      stepper.setEnableActiveState(LOW);
      stepper.enable();
      running = true;
    }
    mutex_enter_blocking(&commandMutex);
    completedRequestId = request.id;
    mutex_exit(&commandMutex);
  }
  // Commands are processed between revolutions; rotate() manages STEP timing.
  if (running) stepper.rotate(360);
}
