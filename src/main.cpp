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
short mode = 1;
double angle = 360;
ConfigurableA4988 stepper(motorSteps, DIR_PIN, STEP_PIN, ENABLE_PIN, MS1_PIN, MS2_PIN, MS3_PIN);

enum class InputState { Mode, MotorSteps, Microsteps, Speed, Angle, Starting, Running, Stopping, Idle };
InputState inputState = InputState::Mode;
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
  short mode = 1;
  double angle = 360;
};
MotorRequest motorRequest;
uint32_t completedRequestId = 0;
uint32_t finishedMoveId = 0;
uint32_t pendingRequestId = 0; // Core 0 only.

void requestMotor(MotorCommand command) {
  mutex_enter_blocking(&commandMutex);
  motorRequest = {command, motorSteps, microsteps, speed, ++pendingRequestId, mode, angle};
  mutex_exit(&commandMutex);
}

void prompt() {
  switch (inputState) {
    case InputState::Mode:
      Serial.print("mode (1=speed, 2=position) ["); Serial.print(mode); break;
    case InputState::MotorSteps:
      Serial.print("MOTOR_STEPS (1..32767) ["); Serial.print(motorSteps); break;
    case InputState::Microsteps:
      Serial.print("MICROSTEPS (1,2,4,8,16) ["); Serial.print(microsteps); break;
    case InputState::Speed:
      Serial.print("speed RPM (0.1..300) ["); Serial.print(speed); break;
    case InputState::Angle:
      Serial.print("angle degrees (-360000..360000, relative) ["); Serial.print(angle); break;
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
  if (inputState == InputState::Running && mode == 2) {
    mutex_enter_blocking(&commandMutex);
    bool finished = finishedMoveId == pendingRequestId;
    mutex_exit(&commandMutex);
    if (finished) {
      inputState = InputState::Idle;
      Serial.println("Move complete. Motor stopped (driver disabled).");
      Serial.println("Send config to configure the next move.");
    }
    return;
  }
  if (inputState != InputState::Starting && inputState != InputState::Stopping) return;
  mutex_enter_blocking(&commandMutex);
  bool completed = completedRequestId == pendingRequestId;
  mutex_exit(&commandMutex);
  if (!completed) return;
  if (inputState == InputState::Stopping) {
    inputState = InputState::Mode;
    Serial.println("Motor stopped. Configure parameters.");
    prompt();
  } else {
    inputState = InputState::Running;
    Serial.print("Running: mode="); Serial.print(mode);
    Serial.print(", MOTOR_STEPS="); Serial.print(motorSteps);
    Serial.print(", MICROSTEPS="); Serial.print(microsteps);
    Serial.print(", speed="); Serial.print(speed); Serial.println(" RPM");
    if (mode == 2) { Serial.print("Relative angle="); Serial.print(angle); Serial.println(" degrees"); }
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

  if (inputState == InputState::Running || inputState == InputState::Idle) {
    if (strcmp(value, "config") == 0) startConfiguration();
    else Serial.println("Send config to stop and configure.");
    return;
  }

  char *end = nullptr;
  double number = *value ? strtod(value, &end) : 0;
  bool valid = !*value || (end != value && *end == '\0' && isfinite(number));
  if (valid && *value) {
    switch (inputState) {
      case InputState::Mode:
        valid = number == 1 || number == 2;
        if (valid) mode = static_cast<short>(number);
        break;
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
      case InputState::Angle:
        // Bound the move so the library's signed 32-bit step count cannot overflow.
        valid = number >= -360000 && number <= 360000;
        if (valid) angle = number;
        break;
      default: break;
    }
  }
  if (!valid) {
    Serial.println("Invalid value.");
    prompt();
    return;
  }
  if (inputState == InputState::Mode) inputState = InputState::MotorSteps;
  else if (inputState == InputState::MotorSteps) inputState = InputState::Microsteps;
  else if (inputState == InputState::Microsteps) inputState = InputState::Speed;
  else {
    // Reject combinations that demand impractically short STEP periods.
    if (60000000.0 / motorSteps / microsteps / speed < 4.0) {
      Serial.println("STEP period must be >= 4 us. Enter a lower speed.");
      prompt();
      return;
    }
    if (inputState == InputState::Speed && mode == 2) {
      inputState = InputState::Angle;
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
    else if (inputState == InputState::Idle) Serial.println("Motor stopped. Send config to configure the next move.");
    else if (inputState == InputState::Starting || inputState == InputState::Stopping)
      Serial.println("Waiting for motor...");
    else prompt();
  } else if (!Serial) connected = false;
  readSerial();
}

void loop1() {
  static bool running = false;
  static short activeMode = 1;
  static double activeAngle = 360;
  static uint32_t activeMoveId = 0;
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
      activeMode = request.mode;
      activeAngle = request.angle;
      activeMoveId = request.id;
      running = true;
    }
    mutex_enter_blocking(&commandMutex);
    completedRequestId = request.id;
    mutex_exit(&commandMutex);
  }
  // Commands are processed after rotate() returns; it manages STEP timing.
  if (running) {
    if (activeMode == 1) stepper.rotate(360);
    else {
      stepper.rotate(activeAngle);
      stepper.disable();
      running = false;
      // Release motor excitation before reporting completion to core 0.
      mutex_enter_blocking(&commandMutex);
      finishedMoveId = activeMoveId;
      mutex_exit(&commandMutex);
    }
  }
}
