/*
 * OAPA DC counter - first bench sketch
 * Arduino Uno + L298 + two DC gear motors with quadrature encoder
 *
 * Speaks the hand-move part of the OAPA line protocol (the 1.2.3 wire
 * contract: ? ! $H $J= X<n> Y<n>), so the N.I.N.A. TPPA plugin, or a plain
 * serial terminal, can drive it like a stepper board. One encoder count is
 * one "step". See github.com/michelebergo/oapa-firmware, PROTOCOL.md.
 *
 * There is no servo loop. A move is: run until N counts, slow down near the
 * target, cover the last counts with short bumps (drive briefly, brake, look
 * at the counter, again), brake. How early to slow down is learnt from the
 * motor itself, move after move. The encoder is only a counter; the plate
 * solve stays the real position reference.
 *
 * Not implemented here: the alignment commands of protocol version 1
 * ($P? $E= $F= ...). They are answered "ok" like any unknown command, which
 * is how a host learns they are missing.
 *
 * Wiring (Uno, 5 V logic, so the 5 V TTL encoder connects directly):
 *
 *   D2  encoder A, X motor (azimuth)     INT0
 *   D3  encoder A, Y motor (altitude)    INT1
 *   D4  encoder B, X motor
 *   D5  encoder B, Y motor
 *   D7  L298 IN1   X motor
 *   D8  L298 IN2   X motor
 *   D9  L298 ENA   X motor (PWM, remove the ENA jumper)
 *   D10 L298 ENB   Y motor (PWM, remove the ENB jumper)
 *   D11 L298 IN3   Y motor
 *   D12 L298 IN4   Y motor
 *   GND common between Uno, L298 and encoders; encoder Vcc from the Uno 5 V
 *
 * Fit a 10 k resistor from ENA to GND and from ENB to GND: the L298 inputs
 * float HIGH while the Uno is in reset, and the pull-downs keep the motors
 * off during that time. D13 is avoided because the bootloader blinks it.
 *
 * The Uno restarts when a program opens its serial port, and it is deaf for
 * about a second after that. If the plugin does not find the board, put a
 * 10 uF capacitor between RESET (+) and GND (-) after uploading: it disables
 * the restart (remove it to upload again).
 */

#include <Arduino.h>

// Reported in the status frame. The plugin released today reads it as the
// firmware version of an OAPA board; this sketch implements the 1.2.3 wire
// contract, hence the number. SKETCH_VERSION is this sketch's own version.
#define FW_VERSION "1.2.3"
#define SKETCH_VERSION "dc-uno-0.5"

// ---------------------------------------------------------------------------
// Pins
// ---------------------------------------------------------------------------

#define ENC_X_A 2
#define ENC_Y_A 3
#define ENC_X_B 4
#define ENC_Y_B 5
#define X_IN1 7
#define X_IN2 8
#define X_PWM 9
#define Y_PWM 10
#define Y_IN1 11
#define Y_IN2 12

// ---------------------------------------------------------------------------
// Tuning. Counts are encoder edges on channel A: 2 per encoder pulse, so a
// 100 ppr encoder gives 200 counts per motor revolution.
// ---------------------------------------------------------------------------

// Swap the sense of an axis without rewiring (like swapping the motor wires
// and the encoder channels together). The encoder polarity itself is learnt
// on the first move, see WRONG_WAY_COUNTS.
const bool X_MOTOR_INVERT = false;
const bool Y_MOTOR_INVERT = false;

const uint8_t CREEP_PWM = 70;        // drive level for the last counts (0-255)
const long SLOW_ZONE = 700;          // counts before the target where the approach starts, at least

// A motor at speed needs room to slow down, and how much depends on the motor
// and the driver. The sketch measures it: every time it brakes from speed it
// notes how many counts that took, and starts the next approach that much
// earlier. Kept as counts of room per count/SPEED_MS of speed, times 16.
const unsigned int BRAKE_GAIN_START = 16 * 16;
const unsigned int BRAKE_GAIN_MAX = 16 * 400;
// In the approach the speed allowed falls with the distance left: remaining
// counts / APPROACH_DIV per SPEED_MS, between APPROACH_MIN and APPROACH_MAX.
// Above it the motor is braked, below it driven at the creep level.
const long APPROACH_DIV = 20;
const long APPROACH_MIN = 2;
const long APPROACH_MAX = 30;
const unsigned long SPEED_MS = 10;   // speed is measured over this window

// The last counts are covered in bumps: drive for a moment, brake, wait for
// the counter to go quiet, look how far it went. The sketch learns how many
// counts a bump of a given length covers on this motor, and sizes each bump
// to cover about half of what is left, so it closes in without passing the
// target. Bump lengths are in ticks of 250 microseconds.
const long FINE_ZONE = 400;              // counts before the target where bumps start
const unsigned long BUMP_REST_MS = 20;   // counter quiet for this long: the bump is over
const unsigned long BUMP_TICK_US = 250;
const unsigned int BUMP_TICKS_START = 8; // 2 ms
const unsigned int BUMP_TICKS_FIRM = 24; // a bump this long that moves nothing needs more drive
const unsigned int BUMP_TICKS_MAX = 120; // 30 ms

const unsigned long KICK_MS = 40;    // no count for this long while driving: push harder
const uint8_t KICK_STEP = 8;         // by this much each time
const unsigned long STALL_MS = 1000; // no progress for this long: give up, stop the axis
const unsigned int STUCK_EDGES = 400; // this many encoder edges without progress: stop at once
const unsigned long SETTLE_MS = 100; // counts quiet for this long after braking: move over

// A finished move reports its target when it stopped within this many counts
// of it, and carries the difference into the next move so it does not add
// up. Outside this window the true count is reported.
const long POS_TOLERANCE = 25;

// The encoder counts backwards for this many counts at the start of a move:
// its polarity is the other way round, flip it and carry on.
const long WRONG_WAY_COUNTS = 40;

// Feed value of a jog, "steps" per second, as the stepper firmware clamps it.
// Here it only scales the drive level between CREEP_PWM and full.
const float DEFAULT_FEED = 2000;
const float FEED_MIN = 50;
const float FEED_MAX = 3000;

// ---------------------------------------------------------------------------
// Types. They must stay above the first function: the Arduino IDE writes its
// own function prototypes just before the first function, and a prototype
// that mentions Axis fails to compile if Axis is declared further down.
// ---------------------------------------------------------------------------

enum AxisState : uint8_t { AXIS_IDLE, AXIS_RUN, AXIS_SETTLE };

// Why the last move was given up, shown by $D?.
const uint8_t FAULT_NONE = 0;
const uint8_t FAULT_NO_COUNTS = 1;      // motor driven, no encoder edges: encoder not connected or not powered, or motor not turning
const uint8_t FAULT_COUNT_STUCK = 2;    // edges arrive but the count goes nowhere: one encoder channel (B) is missing

struct Axis {
  uint8_t in1, in2, pwmPin;
  bool motorInvert;
  AxisState state;
  long target;        // counts
  long startCount;    // count where the current move began
  int8_t dir;         // +1 / -1 while moving
  uint8_t fastPwm;    // drive level outside the approach, from the feed value
  uint8_t kick;       // extra drive added against stiction, learnt and kept between moves
  bool replan;        // a new target arrived while moving the other way
  bool truthful;      // stopped or stalled: the position becomes the true count
  long lastCount;
  unsigned long lastChangeMs;
  unsigned long lastKickMs;
  long speedCount;
  unsigned long speedMs;
  long speed;         // counts per SPEED_MS
  unsigned int brakeGain; // learnt room to slow down, see BRAKE_GAIN_START
  bool brakeTiming;   // a slow-down from speed is being measured
  long brakeStartCount;
  long brakeStartSpeed;
  long lastBrakeCounts; // counts the last slow-down from speed took
  bool fine;          // inside the fine zone, moving in bumps
  bool bumping;       // a bump is driving
  unsigned int bumpTicks; // length of the bump in progress or just done
  unsigned int bumpRefTicks; // learnt: a bump this long ...
  long bumpRefMoved;         // ... covered this many counts; 0 = not known yet
  unsigned long bumpStartUs;
  unsigned long bumpStartMs;
  long bumpStartCount;
  long bumpGoal;      // counts the running bump is meant to cover, 0 = none yet
  long bestProgress;  // furthest the count has been from the start of this move
  unsigned long progressMs; // when it last got further
  unsigned int progressEdges;
  uint8_t fault;      // FAULT_* of the last move
  long lastError;     // where the last move ended, minus its target
  unsigned int stalls;
  unsigned int flips;
};

// ---------------------------------------------------------------------------
// Encoders
// ---------------------------------------------------------------------------

volatile long encCount[2] = {0, 0};
volatile int8_t encSign[2] = {1, 1};
// Every edge seen on channel A, whichever way it counted. A motor that turns
// with edges arriving and a count that goes nowhere has lost channel B.
volatile unsigned int encEdges[2] = {0, 0};

#ifndef HOST_SIM
// One interrupt per edge of channel A; channel B gives the direction.
void isrX() {
  uint8_t p = PIND;
  encEdges[0]++;
  if (((p >> ENC_X_A) & 1) == ((p >> ENC_X_B) & 1)) encCount[0] -= encSign[0];
  else encCount[0] += encSign[0];
}

void isrY() {
  uint8_t p = PIND;
  encEdges[1]++;
  if (((p >> ENC_Y_A) & 1) == ((p >> ENC_Y_B) & 1)) encCount[1] -= encSign[1];
  else encCount[1] += encSign[1];
}
#endif

long readCount(uint8_t i) {
  noInterrupts();
  long c = encCount[i];
  interrupts();
  return c;
}

unsigned int readEdges(uint8_t i) {
  noInterrupts();
  unsigned int e = encEdges[i];
  interrupts();
  return e;
}

// ---------------------------------------------------------------------------
// Axes
// ---------------------------------------------------------------------------

Axis axes[2] = {
  {X_IN1, X_IN2, X_PWM, X_MOTOR_INVERT, AXIS_IDLE, 0, 0, 1, 0, 0, false, false, 0, 0, 0, 0, 0, 0,
   BRAKE_GAIN_START, false, 0, 0, 0,
   false, false, BUMP_TICKS_START, 0, 0, 0, 0, 0, 0,
   0, 0, 0, FAULT_NONE, 0, 0, 0},
  {Y_IN1, Y_IN2, Y_PWM, Y_MOTOR_INVERT, AXIS_IDLE, 0, 0, 1, 0, 0, false, false, 0, 0, 0, 0, 0, 0,
   BRAKE_GAIN_START, false, 0, 0, 0,
   false, false, BUMP_TICKS_START, 0, 0, 0, 0, 0, 0,
   0, 0, 0, FAULT_NONE, 0, 0, 0},
};

void drive(Axis &a, int8_t dir, uint8_t pwm) {
  bool forward = (dir > 0) != a.motorInvert;
  digitalWrite(a.in1, forward ? HIGH : LOW);
  digitalWrite(a.in2, forward ? LOW : HIGH);
  analogWrite(a.pwmPin, pwm);
}

// Both inputs low with the bridge enabled shorts the motor: it stops fast and
// resists being turned, and no supply current flows.
void brake(Axis &a) {
  digitalWrite(a.in1, LOW);
  digitalWrite(a.in2, LOW);
  analogWrite(a.pwmPin, 255);
}

// Position as the host sees it.
long reportedPosition(uint8_t i) {
  Axis &a = axes[i];
  long c = readCount(i);
  if (a.state == AXIS_IDLE && labs(c - a.target) <= POS_TOLERANCE) return a.target;
  return c;
}

bool anyAxisBusy() {
  return axes[0].state != AXIS_IDLE || axes[1].state != AXIS_IDLE;
}

void beginMove(Axis &a, long c) {
  long distance = a.target - c;
  if (distance == 0) {
    a.state = AXIS_IDLE;
    a.lastError = 0;
    return;
  }
  unsigned long now = millis();
  a.dir = distance > 0 ? 1 : -1;
  a.startCount = c;
  a.lastCount = c;
  a.lastChangeMs = now;
  a.lastKickMs = now;
  a.speedCount = c;
  a.speedMs = now;
  a.speed = 0;
  a.brakeTiming = false;
  a.bestProgress = 0;
  a.progressMs = now;
  a.progressEdges = readEdges((uint8_t)(&a - axes));
  a.fault = FAULT_NONE;
  a.fine = false;
  a.bumping = false;
  a.state = AXIS_RUN;
}

// A slow-down from speed has ended after `counts`: remember how much room the
// motor needs. `enough` is false when the target was passed before the motor
// had slowed down. The estimate rises at once and comes down slowly.
void learnBrake(Axis &a, long counts, bool enough) {
  a.brakeTiming = false;
  a.lastBrakeCounts = counts;
  if (a.brakeStartSpeed <= 0) return;
  long measured = counts * 16 / a.brakeStartSpeed;
  measured += enough ? measured / 4 : measured; // margin; double it when it fell short
  if (measured > BRAKE_GAIN_MAX) measured = BRAKE_GAIN_MAX;
  if (measured >= (long)a.brakeGain) a.brakeGain = (unsigned int)measured;
  else a.brakeGain = (unsigned int)((3L * a.brakeGain + measured) / 4);
}

// Integer square root, rounded down.
long isqrt(long n) {
  long root = 0;
  long bit = 1L << 28;
  while (bit > n) bit >>= 2;
  while (bit != 0) {
    if (n >= root + bit) {
      n -= root + bit;
      root = (root >> 1) + bit;
    } else {
      root >>= 1;
    }
    bit >>= 2;
  }
  return root;
}

// The last counts of a move. Never drives backward: a bump that goes past the
// target ends the move there, and the difference is carried into the next one.
void serviceFine(Axis &a, long c, unsigned long now, long remaining) {
  if (!a.fine) {
    // Just arrived, possibly still rolling: come to rest before the first bump.
    a.fine = true;
    a.bumping = false;
    a.bumpGoal = 0;
    a.bumpStartMs = now;
    brake(a);
    return;
  }
  if (a.bumping) {
    if (micros() - a.bumpStartUs < (unsigned long)a.bumpTicks * BUMP_TICK_US) return;
    brake(a);
    a.bumping = false;
    a.bumpStartMs = now; // start of the rest
    return;
  }
  if (now - a.lastChangeMs < BUMP_REST_MS || now - a.bumpStartMs < BUMP_REST_MS) return;

  // What did the last bump do?
  bool stuck = false;
  if (a.bumpGoal > 0) {
    long moved = (c - a.bumpStartCount) * a.dir;
    if (moved <= 0) {
      // Nothing moved: a longer bump first, then a harder one.
      stuck = true;
      if (a.bumpTicks < BUMP_TICKS_FIRM) a.bumpTicks += 4;
      else if (a.kick <= 255 - KICK_STEP) a.kick += KICK_STEP;
      else if (a.bumpTicks < BUMP_TICKS_MAX) a.bumpTicks += 4;
    } else {
      a.bumpRefTicks = a.bumpTicks;
      a.bumpRefMoved = moved;
    }
  }

  // Size this bump for half of what is left, from the last bump that moved.
  // The motor is still picking up speed during a bump, so distance grows
  // faster than length: a longer bump is scaled by the square root of the
  // distance wanted, a shorter one in proportion. Both err on the side of
  // stopping short.
  a.bumpGoal = remaining > 1 ? remaining / 2 : 1;
  if (!stuck && a.bumpRefMoved > 0) {
    long ticks;
    if (a.bumpGoal >= a.bumpRefMoved) ticks = (long)a.bumpRefTicks * isqrt(a.bumpGoal * 256 / a.bumpRefMoved) / 16;
    else ticks = (long)a.bumpRefTicks * a.bumpGoal / a.bumpRefMoved;
    if (ticks < 1) {
      // Even the shortest bump goes further than wanted: push less hard.
      ticks = 1;
      if (a.kick >= KICK_STEP / 2) a.kick -= KICK_STEP / 2;
    }
    a.bumpTicks = ticks > (long)BUMP_TICKS_MAX ? BUMP_TICKS_MAX : (unsigned int)ticks;
  }
  a.bumpStartCount = c;
  a.bumpStartMs = now;
  a.bumpStartUs = micros();
  a.bumping = true;
  unsigned int level = (unsigned int)CREEP_PWM + a.kick;
  drive(a, a.dir, level > 255 ? 255 : (uint8_t)level);
}

void enterSettle(Axis &a, long c) {
  brake(a);
  a.state = AXIS_SETTLE;
  a.lastCount = c;
  a.lastChangeMs = millis();
}

void setTarget(uint8_t i, long target, uint8_t fastPwm) {
  Axis &a = axes[i];
  long c = readCount(i);
  a.target = target;
  a.fastPwm = fastPwm;
  a.truthful = false;
  if (a.state == AXIS_IDLE) {
    beginMove(a, c);
    return;
  }
  int8_t wanted = target > c ? 1 : -1;
  if (a.state == AXIS_RUN && target != c && wanted == a.dir) return; // same way: keep going
  // The other way, or already braking: come to rest first, then start again.
  a.replan = true;
  if (a.state == AXIS_RUN) enterSettle(a, c);
}

void stopAxis(uint8_t i) {
  Axis &a = axes[i];
  if (a.state == AXIS_IDLE) return;
  a.replan = false;
  a.truthful = true;
  if (a.state == AXIS_RUN) enterSettle(a, readCount(i));
}

void serviceAxis(uint8_t i) {
  Axis &a = axes[i];
  if (a.state == AXIS_IDLE) return;

  long c = readCount(i);
  unsigned long now = millis();
  if (c != a.lastCount) {
    a.lastCount = c;
    a.lastChangeMs = now;
  }

  if (a.state == AXIS_SETTLE) {
    if (now - a.lastChangeMs < SETTLE_MS) return;
    if (a.truthful) {
      a.truthful = false;
      a.target = c;
    }
    if (a.replan) {
      a.replan = false;
      beginMove(a, c);
      return;
    }
    a.lastError = c - a.target;
    a.state = AXIS_IDLE;
    return;
  }

  // AXIS_RUN
  if ((c - a.startCount) * a.dir < -WRONG_WAY_COUNTS) {
    // Driving forward and counting backward: the encoder polarity is
    // reversed. Flip it and mirror the count around the start of the move.
    noInterrupts();
    encSign[i] = -encSign[i];
    encCount[i] = 2 * a.startCount - encCount[i];
    c = encCount[i];
    interrupts();
    a.lastCount = c;
    a.speedCount = c;
    a.bestProgress = labs(c - a.startCount);
    a.progressMs = now;
    a.flips++;
  }

  long remaining = (a.target - c) * a.dir;
  if (remaining <= 0) {
    if (a.brakeTiming) learnBrake(a, labs(c - a.brakeStartCount), false);
    enterSettle(a, c);
    return;
  }

  // The count has to keep getting further from where the move started. A
  // count that only flickers (one encoder channel missing) is not progress,
  // and neither is silence: either way the motor is stopped here, so a bad
  // encoder can never leave it running.
  long progress = labs(c - a.startCount);
  if (progress > a.bestProgress) {
    a.bestProgress = progress;
    a.progressMs = now;
    a.progressEdges = readEdges(i);
  } else {
    unsigned int edges = readEdges(i) - a.progressEdges;
    bool stuck = edges > STUCK_EDGES; // turning, and the count is not following: stop at once
    if (stuck || now - a.progressMs >= STALL_MS) {
      a.fault = stuck || edges > 20 ? FAULT_COUNT_STUCK : FAULT_NO_COUNTS;
      a.stalls++;
      a.truthful = true;
      // What was learnt while pushing against nothing is not worth keeping.
      a.kick = 0;
      a.bumpTicks = BUMP_TICKS_START;
      a.bumpRefMoved = 0;
      enterSettle(a, c);
      return;
    }
  }

  if (now - a.speedMs >= SPEED_MS) {
    a.speed = labs(c - a.speedCount);
    a.speedCount = c;
    a.speedMs = now;
  }

  if (a.brakeTiming && a.speed <= APPROACH_MAX) learnBrake(a, labs(c - a.brakeStartCount), true);

  if (remaining <= FINE_ZONE) {
    serviceFine(a, c, now, remaining);
    return;
  }

  // The approach starts earlier the faster the motor is going.
  bool approach = remaining <= SLOW_ZONE + (long)a.brakeGain * a.speed / 16;
  long allowed = remaining / APPROACH_DIV;
  if (allowed < APPROACH_MIN) allowed = APPROACH_MIN;
  if (allowed > APPROACH_MAX) allowed = APPROACH_MAX;
  if (approach && a.speed > allowed) {
    if (!a.brakeTiming && a.speed > 2 * APPROACH_MAX) {
      a.brakeTiming = true;
      a.brakeStartCount = c;
      a.brakeStartSpeed = a.speed;
    }
    brake(a); // too fast for what is left
    if (a.kick >= KICK_STEP / 2) a.kick -= KICK_STEP / 2;
    return;
  }

  if (now - a.lastChangeMs >= KICK_MS && now - a.lastKickMs >= KICK_MS) {
    a.lastKickMs = now;
    a.kick = a.kick > 255 - KICK_STEP ? 255 : a.kick + KICK_STEP;
  }
  uint8_t base = approach ? CREEP_PWM : a.fastPwm;
  if (base < CREEP_PWM) base = CREEP_PWM;
  unsigned int level = (unsigned int)base + a.kick;
  drive(a, a.dir, level > 255 ? 255 : (uint8_t)level);
}

// ---------------------------------------------------------------------------
// Protocol
// ---------------------------------------------------------------------------

char lineBuffer[64];
uint8_t lineLength = 0;
bool lineOverflow = false;

uint8_t pwmFromFeed(float feed) {
  if (feed <= 0) feed = DEFAULT_FEED;
  if (feed < FEED_MIN) feed = FEED_MIN;
  if (feed > FEED_MAX) feed = FEED_MAX;
  float level = CREEP_PWM + (feed - FEED_MIN) * (255 - CREEP_PWM) / (FEED_MAX - FEED_MIN);
  return (uint8_t)(level + 0.5f);
}

// The signed number after `letter` in a jog spec, e.g. -42.5 out of
// "G91G21X-42.5F800". False when the letter is absent.
bool readAxisValue(const char *spec, char letter, float &value) {
  const char *at = strchr(spec, letter);
  if (at == NULL) return false;
  value = atof(at + 1);
  return true;
}

void handleStatusQuery() {
  Serial.print('<');
  Serial.print(anyAxisBusy() ? "Run" : "Idle");
  Serial.print("|MPos:");
  Serial.print((float)reportedPosition(0), 2);
  Serial.print(',');
  Serial.print((float)reportedPosition(1), 2);
  Serial.print(",0.00|V:");
  Serial.print(FW_VERSION);
  Serial.println("|>");
  Serial.println("ok");
}

// Bench diagnostics, not part of the OAPA protocol. Per axis: true count,
// where the last move ended relative to its target, stalls, polarity flips,
// counts the last slow-down from speed took, fault of the last move (0 none,
// 1 no encoder edges, 2 edges but the count is stuck: channel B missing).
void handleDebugQuery() {
  Serial.print("<D|sketch:");
  Serial.print(SKETCH_VERSION);
  for (uint8_t i = 0; i < 2; i++) {
    Serial.print(i == 0 ? "|x:" : "|y:");
    Serial.print(readCount(i));
    Serial.print(',');
    Serial.print(axes[i].lastError);
    Serial.print(',');
    Serial.print(axes[i].stalls);
    Serial.print(',');
    Serial.print(axes[i].flips);
    Serial.print(',');
    Serial.print(axes[i].lastBrakeCounts);
    Serial.print(',');
    Serial.print((unsigned int)axes[i].fault);
  }
  Serial.println("|>");
}

void moveAxis(uint8_t i, bool relative, float value, uint8_t fastPwm) {
  long n = lround(value);
  if (!relative) {
    setTarget(i, n, fastPwm);
    return;
  }
  // Like the stepper firmware: relative to where the axis is now.
  long base = axes[i].state == AXIS_IDLE ? reportedPosition(i) : readCount(i);
  setTarget(i, base + n, fastPwm);
}

void handleJog(const char *spec) {
  bool relative = strstr(spec, "G91") != NULL;
  bool absolute = strstr(spec, "G53") != NULL;
  if (!relative && !absolute) return;

  float feed = 0;
  readAxisValue(spec, 'F', feed);
  uint8_t fastPwm = pwmFromFeed(feed);
  float value;
  if (readAxisValue(spec, 'X', value)) moveAxis(0, relative, value, fastPwm);
  if (readAxisValue(spec, 'Y', value)) moveAxis(1, relative, value, fastPwm);
}

void dispatchCommand(char *line) {
  if (line[0] == '?') {
    handleStatusQuery();
    return;
  }
  if (line[0] == '!') {
    stopAxis(0);
    stopAxis(1);
    Serial.println("ok");
    return;
  }
  if (strncmp(line, "$D", 2) == 0) {
    handleDebugQuery();
    return;
  }
  if (strncmp(line, "$H", 2) == 0) {
    // No endstops: stop and zero in place.
    for (uint8_t i = 0; i < 2; i++) {
      Axis &a = axes[i];
      brake(a);
      noInterrupts();
      encCount[i] = 0;
      interrupts();
      a.state = AXIS_IDLE;
      a.replan = false;
      a.truthful = false;
      a.target = 0;
      a.lastError = 0;
    }
    Serial.println("ok");
    return;
  }
  if (strncmp(line, "$J=", 3) == 0) {
    handleJog(line + 3);
    Serial.println("ok");
    return;
  }
  if (line[1] == 0) {
    Serial.println("error");
    return;
  }

  // Direct move: X2000, Y-500; "X 2000" and "X+2000" are taken too.
  char first = line[0];
  if (first == 'X' || first == 'Y') {
    const char *number = line + 1;
    while (*number == ' ') number++;
    if (*number == '+') number++;
    if (isdigit(*number) || (*number == '-' && isdigit(number[1]))) {
      moveAxis(first == 'X' ? 0 : 1, true, (float)atol(number), pwmFromFeed(DEFAULT_FEED));
      Serial.println("ok");
      return;
    }
  }

  // Driver settings (CX600, HY25, SX16) and anything unknown: acknowledged
  // and ignored. The host must never be left waiting for a reply.
  Serial.println("ok");
}

// ---------------------------------------------------------------------------
// Setup and loop
// ---------------------------------------------------------------------------

void setup() {
  // Motors off before anything else.
  for (uint8_t i = 0; i < 2; i++) {
    pinMode(axes[i].pwmPin, OUTPUT);
    digitalWrite(axes[i].pwmPin, LOW);
    pinMode(axes[i].in1, OUTPUT);
    pinMode(axes[i].in2, OUTPUT);
    digitalWrite(axes[i].in1, LOW);
    digitalWrite(axes[i].in2, LOW);
  }

  pinMode(ENC_X_A, INPUT_PULLUP);
  pinMode(ENC_X_B, INPUT_PULLUP);
  pinMode(ENC_Y_A, INPUT_PULLUP);
  pinMode(ENC_Y_B, INPUT_PULLUP);

#ifndef HOST_SIM
  // Timer1 drives D9 and D10. Prescaler 1 gives 31 kHz PWM: silent, and
  // gentler on the precious-metal brushes than the default 490 Hz. If the
  // motors do not start cleanly at low levels, 0x02 (3.9 kHz, audible) is
  // the fallback. millis() runs on Timer0 and is not affected.
  TCCR1B = (TCCR1B & 0xF8) | 0x01;

  attachInterrupt(digitalPinToInterrupt(ENC_X_A), isrX, CHANGE);
  attachInterrupt(digitalPinToInterrupt(ENC_Y_A), isrY, CHANGE);
#endif

  for (uint8_t i = 0; i < 2; i++) brake(axes[i]);

  // No boot banner: the board stays silent until the first command.
  Serial.begin(115200);
}

void loop() {
  serviceAxis(0);
  serviceAxis(1);

  while (Serial.available()) {
    char c = Serial.read();
    if (c == '\n' || c == '\r') {
      if (lineOverflow) {
        Serial.println("ok"); // longer than any command: unknown
      } else {
        // Typed by hand as well as sent by a program: drop the spaces around
        // the command and take lower case too.
        while (lineLength > 0 && lineBuffer[lineLength - 1] == ' ') lineLength--;
        lineBuffer[lineLength] = 0;
        char *line = lineBuffer;
        while (*line == ' ') line++;
        for (char *p = line; *p; p++) *p = toupper(*p);
        if (*line) dispatchCommand(line);
      }
      lineLength = 0;
      lineOverflow = false;
    } else if (lineLength < sizeof(lineBuffer) - 1) {
      lineBuffer[lineLength++] = c;
    } else {
      lineOverflow = true;
    }
    serviceAxis(0);
    serviceAxis(1);
  }
}
