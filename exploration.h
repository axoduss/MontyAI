// Autonomous exploration. Included after the firmware's shared state and prototypes.
enum ExplorePhase { EXP_OFF, EXP_SCAN, EXP_ALIGN, EXP_DRIVE, EXP_PAUSED };
static SemaphoreHandle_t exploreMutex = nullptr;
static ExplorePhase explorePhase = EXP_OFF;
static uint32_t exploreStarted = 0, explorePhaseStarted = 0;
static float exploreTargetYaw = 0, exploreClearance = 0;
static bool exploreAwaitFront = false;
static uint8_t exploreSpeed = 170;
static const uint32_t EXP_MAX_MS = 180000, EXP_DRIVE_MS = 4000;
static const uint32_t EXP_ALIGN_TIMEOUT_MS = 3000, EXP_SENSOR_MAX_AGE_MS = 1000;
static const float EXP_CLEAR_CM = 65.0f, EXP_STOP_CM = 40.0f;

bool requestUsScan();
bool cancelUsScan();

static float exploreYawDiff(float target, float current) {
  float d = target - current;
  while (d > 180) d -= 360;
  while (d < -180) d += 360;
  return d;
}

static const char* explorePhaseName(ExplorePhase p) {
  switch (p) {
    case EXP_SCAN: return "scan";
    case EXP_ALIGN: return "align";
    case EXP_DRIVE: return "drive";
    case EXP_PAUSED: return "paused";
    default: return "off";
  }
}

// Called with exploreMutex held. Reasons are fixed firmware strings.
static void exploreReport(const char* reason) {
  char payload[180];
  snprintf(payload, sizeof(payload),
    "{\"event\":\"explore_state\",\"phase\":\"%s\",\"reason\":\"%s\",\"target_yaw\":%.1f,\"clearance_cm\":%.1f}",
    explorePhaseName(explorePhase), reason, exploreTargetYaw, exploreClearance);
  if (wsCmdConnected) enqueueCmdMessage(payload);
}

static void exploreEndLocked(ExplorePhase next, const char* reason) {
  if (explorePhase == EXP_SCAN) cancelUsScan();
  motorStop();
  explorePhase = next;
  exploreReport(reason);
}

// Stop on a physical event without allowing the bumper task's recovery motion.
static bool explorePhysicalStop(const char* reason) {
  if (!exploreMutex) return false;
  xSemaphoreTake(exploreMutex, portMAX_DELAY);
  bool active = explorePhase != EXP_OFF && explorePhase != EXP_PAUSED;
  if (active) exploreEndLocked(EXP_OFF, reason);
  bool scanActive = cancelUsScan();
  xSemaphoreGive(exploreMutex);
  return active || scanActive;
}

static bool exploreOwnsMotion() {
  if (!exploreMutex) return false;
  xSemaphoreTake(exploreMutex, portMAX_DELAY);
  bool active = explorePhase != EXP_OFF;
  xSemaphoreGive(exploreMutex);
  return active;
}

static void exploreCommand(const char* action) {
  if (!exploreMutex) return;
  xSemaphoreTake(exploreMutex, portMAX_DELAY);
  if (strcmp(action, "stop") == 0) {
    if (explorePhase != EXP_OFF) exploreEndLocked(EXP_OFF, "stop_requested");
  } else if (strcmp(action, "pause") == 0) {
    if (explorePhase != EXP_OFF && explorePhase != EXP_PAUSED)
      exploreEndLocked(EXP_PAUSED, "paused_by_user");
  } else if (strcmp(action, "start") == 0 || strcmp(action, "resume") == 0) {
    bool allowed = (strcmp(action, "start") == 0 && explorePhase == EXP_OFF) ||
                   (strcmp(action, "resume") == 0 && explorePhase == EXP_PAUSED);
    xSemaphoreTake(usMutex, portMAX_DELAY);
    bool busy = usState.scanRequested || usState.scanInProgress || usState.mode == US_MODE_FOLLOW;
    xSemaphoreGive(usMutex);
    if (allowed && !busy && !motorsRunning && !bumperRecoveryActive && wsCmdConnected && diagImuInitOk && diagUsInitOk &&
        digitalRead(BUMPER_LEFT_PIN) != HIGH && digitalRead(BUMPER_RIGHT_PIN) != HIGH) {
      if (explorePhase == EXP_OFF) exploreStarted = millis();
      explorePhase = EXP_SCAN;
      explorePhaseStarted = millis();
      // The ultrasonic task requests the scan on its next iteration.
      exploreReport("scan_requested");
    } else {
      exploreReport("start_unavailable");
    }
  }
  xSemaphoreGive(exploreMutex);
}

// Runs in the ultrasonic task after each fresh distance measurement, or after a scan.
static void exploreTick(float rawDistance, bool freshDistance) {
  if (!exploreMutex) return;
  xSemaphoreTake(exploreMutex, portMAX_DELAY);
  uint32_t now = millis();
  if (explorePhase == EXP_SCAN) {
    // A scan is requested once per cycle. The sentinel distinguishes it from completion.
    if (explorePhaseStarted != 0) {
      if (requestUsScan()) explorePhaseStarted = 0;
    } else {
      xSemaphoreTake(usMutex, portMAX_DELAY);
      bool busy = usState.scanRequested || usState.scanInProgress;
      bool complete = usState.scanComplete;
      const char* scanReason = usScanStopReason;
      float angles[36], distances[36];
      uint8_t count = usState.scanPoints;
      if (!busy && complete) {
        for (int i = 0; i < count && i < 36; ++i) {
          angles[i] = usState.scanAngles[i]; distances[i] = usState.scanData[i];
        }
      }
      xSemaphoreGive(usMutex);
      if (!busy) {
        if (!complete || count < 3) {
          exploreEndLocked(EXP_OFF, scanReason);
        } else if (usRightYawSign == 0) {
          exploreEndLocked(EXP_OFF, "yaw_inconsistent");
        } else {
          // Prefer a wide opening, with a bias toward the current heading.
          float best = -10000, target = 0;
          for (int i = 0; i < count && i < 36; ++i) {
            int prev = (i + count - 1) % count, next = (i + 1) % count;
            if (distances[i] < EXP_CLEAR_CM || distances[prev] < EXP_CLEAR_CM ||
                distances[next] < EXP_CLEAR_CM) continue;
            float delta = exploreYawDiff(angles[i], imuYawDeg);
            float clearance = fminf(150.0f, fminf(distances[i], fminf(distances[prev], distances[next])));
            float score = clearance - fabsf(delta) * 0.35f;
            if (score > best) { best = score; target = angles[i]; }
          }
          if (best == -10000) {
            exploreEndLocked(EXP_OFF, "no_clear_direction");
          } else {
            exploreTargetYaw = target;
            exploreClearance = best + fabsf(exploreYawDiff(target, imuYawDeg)) * 0.35f;
            explorePhase = EXP_ALIGN;
            exploreAwaitFront = false;
            explorePhaseStarted = now;
            exploreReport("direction_selected");
          }
        }
      }
    }
  } else if (explorePhase == EXP_ALIGN) {
    float diff = exploreYawDiff(exploreTargetYaw, imuYawDeg);
    if (fabsf(diff) <= 8) {
      if (!exploreAwaitFront) {
        motorStop();
        exploreAwaitFront = true;
      } else if (freshDistance && rawDistance >= EXP_CLEAR_CM) {
        motorForward(exploreSpeed);
        if (motorsRunning && motorDirection == MOT_DIR_FORWARD) {
          motorStopTime = now + EXP_DRIVE_MS + 250;
          explorePhase = EXP_DRIVE; explorePhaseStarted = now;
          exploreReport("driving");
        } else exploreEndLocked(EXP_OFF, "forward_blocked");
      } else if (freshDistance) {
        explorePhase = EXP_SCAN; explorePhaseStarted = now;
        exploreReport("front_not_clear");
      }
    } else if (now - explorePhaseStarted > EXP_ALIGN_TIMEOUT_MS) {
      exploreEndLocked(EXP_OFF, "turn_timeout");
    } else {
      exploreAwaitFront = false;
      if (diff * usRightYawSign > 0) {
        if (!motorsRunning || motorSpeedLeft <= 0 || motorSpeedRight >= 0) motorTurnRight(exploreSpeed);
      } else {
        if (!motorsRunning || motorSpeedLeft >= 0 || motorSpeedRight <= 0) motorTurnLeft(exploreSpeed);
      }
      motorStopTime = explorePhaseStarted + EXP_ALIGN_TIMEOUT_MS;
    }
  } else if (explorePhase == EXP_DRIVE) {
    if ((freshDistance && (rawDistance <= 0 || rawDistance < EXP_STOP_CM)) ||
        !motorsRunning || now - explorePhaseStarted >= EXP_DRIVE_MS) {
      motorStop(); explorePhase = EXP_SCAN; explorePhaseStarted = now;
      exploreReport("reassess");
    }
  }
  xSemaphoreGive(exploreMutex);
}

// Independent motor watchdog, including while the scan task is busy.
static void exploreWatchdog() {
  if (!exploreMutex) return;
  xSemaphoreTake(exploreMutex, portMAX_DELAY);
  if (explorePhase != EXP_OFF && explorePhase != EXP_PAUSED) {
    uint32_t now = millis();
    xSemaphoreTake(sensorMutex, portMAX_DELAY);
    bool unsafe = sensorState.freefallDetected || sensorState.tiltAlert ||
      fabsf(sensorState.tiltAngleX) > TILT_THRESHOLD_DEG ||
      fabsf(sensorState.tiltAngleY) > TILT_THRESHOLD_DEG;
    xSemaphoreGive(sensorMutex);
    if (!wsCmdConnected) exploreEndLocked(EXP_OFF, "connection_lost");
    else if (!diagImuInitOk || now - diagLastImuSampleMs > EXP_SENSOR_MAX_AGE_MS)
      exploreEndLocked(EXP_OFF, "imu_stale");
    else if (unsafe) exploreEndLocked(EXP_OFF, "unstable");
    else if (explorePhase == EXP_ALIGN && now - explorePhaseStarted > EXP_ALIGN_TIMEOUT_MS)
      exploreEndLocked(EXP_OFF, "turn_timeout");
    else if (now - exploreStarted > EXP_MAX_MS) exploreEndLocked(EXP_OFF, "mission_timeout");
    else if (explorePhase == EXP_DRIVE && now - diagLastUsSampleMs > EXP_SENSOR_MAX_AGE_MS)
      exploreEndLocked(EXP_OFF, "distance_stale");
  }
  xSemaphoreGive(exploreMutex);
}
