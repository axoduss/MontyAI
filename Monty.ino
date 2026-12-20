/*
 * ROBOT ESP32-S3 N16R8
 * 
 * Arduino IDE 2.3.8 | ESP32 Core 3.x | FreeRTOS
 * 
 * Librerie richieste:
 *   - WebSockets by Markus Sattler (2.x)
 *   - Adafruit NeoPixel
 *   - ArduinoJson (7.x)
 *   - ESP32 core built-in: driver/i2s.h, WiFi.h, ArduinoOTA.h
 */

#include "credentials.h"
#include "display_eyes.h"
#include "esp_heap_caps.h"
#include <Arduino.h>
#include <WiFi.h>
#include <ArduinoOTA.h>
#include <WebSocketsClient.h>
#include <ArduinoJson.h>
#include <Adafruit_NeoPixel.h>
#include "driver/i2s.h"
#include "driver/rtc_io.h"
#include <Adafruit_Sensor.h>
#include <Adafruit_BMP280.h>
#include <MPU6500_WE.h> 


// ─── CONFIG WIFI ─────────────────────────────────────────────────────────────
const char* wifi_ssid     = WIFI_SSID;
const char* wifi_pass     = WIFI_PASSWORD;

// ─── CONFIG SERVER ───────────────────────────────────────────────────────────
const char* SERVER_HOST   = "192.168.1.8"; // IP del PC con il server Python
const uint16_t SERVER_PORT = 8765;
const char* WS_AUDIO_PATH  = "/audio";
const char* WS_CMD_PATH    = "/cmd";

// ─── PIN DEFINITIONS ─────────────────────────────────────────────────────────
// INMP441 - Microfono I2S
#define I2S_MIC_WS    GPIO_NUM_5
#define I2S_MIC_SD    GPIO_NUM_4
#define I2S_MIC_SCK   GPIO_NUM_6
#define I2S_MIC_PORT  I2S_NUM_0

// MAX98357A - Speaker I2S
#define I2S_SPK_LRC   GPIO_NUM_1
#define I2S_SPK_BCLK  GPIO_NUM_2
#define I2S_SPK_DIN   GPIO_NUM_42
#define I2S_SPK_SD    GPIO_NUM_41
#define I2S_SPK_PORT  I2S_NUM_1

// NeoPixel WS2812
#define NEOPIXEL_PIN  48
#define NEOPIXEL_COUNT 20
// Indici della catena: LED 0-3 già presenti, poi due gruppi frontali da 8.
#define NEOPIXEL_EXISTING_START 0
#define NEOPIXEL_EXISTING_COUNT 4
#define NEOPIXEL_FRONT_LEFT_START 4
#define NEOPIXEL_FRONT_COUNT 8
#define NEOPIXEL_FRONT_RIGHT_START (NEOPIXEL_FRONT_LEFT_START + NEOPIXEL_FRONT_COUNT)

// Tipo degli effetti LED: deve stare PRIMA di qualsiasi funzione,
// perché l'IDE Arduino genera i prototipi automaticamente in cima al file.
enum LedEffect : uint8_t { LED_FX_NONE, LED_FX_RAINBOW, LED_FX_BREATHE, LED_FX_SCANNER, LED_FX_BLINK, LED_FX_PATTERN };

// Motore sinistro
#define MOT_L_IN1  GPIO_NUM_19
#define MOT_L_IN2  GPIO_NUM_20
// Motore destro
#define MOT_R_IN1  GPIO_NUM_13
#define MOT_R_IN2  GPIO_NUM_14

// PWM config (LEDC)
#define PWM_FREQ       20000   // 20kHz
#define PWM_RESOLUTION 8      // 8 bit → 0-255
// Canali LEDC (ESP32-S3 ha 8 canali)
#define PWM_CH_L_IN1   0
#define PWM_CH_L_IN2   1
#define PWM_CH_R_IN1   2
#define PWM_CH_R_IN2   3

// ─── BUMPER (microswitch finecorsa) ──────────────────────────────────────────
#define BUMPER_LEFT_PIN   GPIO_NUM_47
#define BUMPER_RIGHT_PIN  GPIO_NUM_11
#define BUMPER_DEBOUNCE_MS 50  // debounce software

// CNY70 rivolti verso il pavimento, ingressi analogici ADC1
#define FLOOR_LEFT_PIN   7
#define FLOOR_RIGHT_PIN  8

// ─── ULTRASUONI HC-SR04 RCWL-9620 ─────────────────────────────────────────────
#define I2C2_SDA              GPIO_NUM_10
#define I2C2_SCL              GPIO_NUM_9
#define I2C2_FREQ             100000
#define US_I2C_ADDR           0x57    // Indirizzo I2C fisso RCWL-9620
#define US_CMD_START          0x01    // Comando avvio misura
#define US_REG_READ           0xAF    // Registro lettura risultato
#define US_MEASURE_DELAY_MS   120  // ms attesa dopo trigger
#define US_MAX_DISTANCE_CM    400   // oltre questo, consideriamo "nessun ostacolo"
#define US_TIMEOUT_US         25000 // timeout echo (~4.3m)
#define US_READ_INTERVAL_MS   150    // lettura ogni 50ms (20Hz)
#define US_ANTICOLLISION_CM   20    // distanza minima anticollisione
#define US_SLOWDOWN_CM        40    // distanza a cui rallentare
#define US_FOLLOW_TARGET_CM   80    // distanza target follow-me
#define US_FOLLOW_TOLERANCE   15    // ±15cm dal target = fermo
#define US_FOLLOW_MAX_CM      200   // oltre questo, perso il target
#define US_FOLLOW_MIN_CM      30    // troppo vicino, indietreggia
#define US_FOLLOW_PWM_MIN    160    // PWM minimo di avviamento da calibrare sul robot
#define US_FOLLOW_PWM_DEFAULT 200  // limite superiore configurabile
#define US_SCAN_STEP_DEG      10    // gradi per step nella scansione 360
#define US_SCAN_SETTLE_MS     150   // ms di attesa dopo rotazione per stabilizzare lettura
#define US_MEDIAN_SAMPLES     3     // letture per mediana (più robusto)



// ─── PARAMETRI AUDIO ─────────────────────────────────────────────────────────
#define SAMPLE_RATE       16000
#define BITS_PER_SAMPLE   16
#define I2S_DMA_BUF_COUNT 4
#define I2S_DMA_BUF_LEN   512
#define AUDIO_CHUNK_SIZE  (I2S_DMA_BUF_LEN * 2) // byte

// ─── VAD (Voice Activity Detection) semplice ─────────────────────────────────
#define VAD_THRESHOLD     1000     // Ampiezza minima RMS
#define VAD_SILENCE_MS    1200    // ms silenzio per chiudere utterance
#define VAD_MIN_SPEECH_MS 300     // ms minimi di parlato valido


// ─── POST-TTS COOLDOWN ──────────────────────────────────────────────────────
volatile uint32_t micEnableAfterMs = 10;  // millis() dopo cui il mic può ascoltare
#define POST_TTS_COOLDOWN_MS  2000        // ms di silenzio forzato dopo TTS (regolabile)


// Indirizzi I2C di default 
#define MPU6500_ADDR 0x68
#define BMP280_ADDR  0x76 


// ─── CONFIGURAZIONE SENSORI IMU ──────────────────────────────────────────────────
#define SENSOR_READ_INTERVAL_MS    20   // Lettura accelerometro a 10Hz (per tap detection)
#define SENSOR_REPORT_INTERVAL_MS  1000  // Invio dati al server ogni 1s
#define TAP_THRESHOLD              0.2f  // Soglia accelerazione per "colpetto" (in g)
#define TAP_COOLDOWN_MS            1000  // Cooldown tra tap consecutivi
#define TILT_THRESHOLD_DEG         20.0f // Gradi di inclinazione per allarme
#define TILT_SUSTAINED_MS          500   // ms di inclinazione continua per triggerare
#define FREEFALL_THRESHOLD         0.3f  // Sotto 0.3g = caduta libera
#define FREEFALL_DURATION_MS       150   // ms di caduta libera per triggerare
#define TEMP_OFFSET                -4.0f  // Offset statico per calibrazione BMP280 (in °C)



// ─── OGGETTI GLOBALI ─────────────────────────────────────────────────────────
WebSocketsClient wsAudio;   // WebSocket per stream audio → server
WebSocketsClient wsCmd;     // WebSocket per comandi JSON ← server

TwoWire Wire1_US = TwoWire(1);  // Bus I2C numero 1 per gli ultrasuoni



Adafruit_NeoPixel strip(NEOPIXEL_COUNT, NEOPIXEL_PIN, NEO_GRB + NEO_KHZ800);
DisplayManager display;

// Per i sensori
Adafruit_BMP280 bmp;
MPU6500_WE mpu = MPU6500_WE(MPU6500_ADDR);





// ─── STATE ───────────────────────────────────────────────────────────────────
enum RobotState { IDLE, LISTENING, PROCESSING, SPEAKING, PLAYING_MUSIC };

// Mutex per proteggere robotState da accessi concorrenti
SemaphoreHandle_t stateMutex;
volatile RobotState robotState = IDLE;

// Getter/setter thread-safe per robotState
RobotState getState() {
  xSemaphoreTake(stateMutex, portMAX_DELAY);
  RobotState s = robotState;
  xSemaphoreGive(stateMutex);
  return s;
}

void setState(RobotState newState) {
  xSemaphoreTake(stateMutex, portMAX_DELAY);
  robotState = newState;
  xSemaphoreGive(stateMutex);
}

bool wsAudioConnected = false;
bool wsCmdConnected   = false;
bool robotStartupEventSent = false;

// Flag per LED override da comandi utente
volatile bool userLedOverride = false;
volatile uint32_t userLedOverrideUntil = 0;
volatile LedEffect ledEffect = LED_FX_NONE;
volatile uint8_t ledFxR = 0, ledFxG = 120, ledFxB = 255;   // colore base degli effetti
volatile uint8_t ledFxSpeed = 5;                            // 1 (lento) – 10 (veloce)
volatile bool userLedPermanent = false;                     // override senza scadenza

// Pattern liberi creati dall'LLM
#define LED_PATTERN_MAX_FRAMES 16
#define LED_PALETTE_MAX 10
uint8_t  ledPatternFrames[LED_PATTERN_MAX_FRAMES][NEOPIXEL_COUNT];
uint32_t ledPalette[LED_PALETTE_MAX];
volatile uint8_t  ledPaletteCount = 0;
volatile uint8_t  ledPatternCount = 0;
volatile uint16_t ledPatternFrameMs = 150;
volatile bool     ledPatternLoop = true;
volatile uint32_t ledPatternStartMs = 0;
#define LED_OVERRIDE_DURATION_MS 60000  // mantieni colore utente per 60s


// Espressione impostata dal server (LLM) — ha priorità sull'automatica
volatile bool serverExpressionActive = false;
EyeExpression serverExpression = EXP_NEUTRAL;




// Struttura per stato sensori (condivisa con altri task se necessario)
struct SensorState {
  uint16_t floorLeftRaw, floorRightRaw;  // ADC 12 bit (0-4095)
  // BMP280
  float temperature;
  float pressure;
  
  // MPU6500 - valori correnti
  float accelX, accelY, accelZ;
  float gyroX, gyroY, gyroZ;
  
  // Valori derivati
  float accelMagnitude;  // |a| = sqrt(x²+y²+z²)
  float tiltAngleX;      // inclinazione asse X (gradi)
  float tiltAngleY;      // inclinazione asse Y (gradi)
  
  // Eventi
  bool tapDetected;
  float tapIntensity;
  bool tiltAlert;
  bool freefallDetected;
  
  // Timestamp
  uint32_t lastTapMs;
  uint32_t tiltStartMs;
  uint32_t freefallStartMs;
};

volatile SensorState sensorState = {};
SemaphoreHandle_t sensorMutex;


// ─── STATO ULTRASUONI ────────────────────────────────────────────────────────
enum UltrasonicMode { 
  US_MODE_MONITOR,      // Solo monitoraggio distanza + anticollisione
  US_MODE_FOLLOW,       // Follow-me
  US_MODE_SCAN          // Scansione 360°
};

struct UltrasonicState {
  float distanceCm;           // Ultima distanza misurata
  float filteredDistanceCm;   // Distanza filtrata (media mobile)
  bool  obstacleDetected;     // Ostacolo sotto soglia anticollisione
  UltrasonicMode mode;        // Modalità corrente
  
  // Follow-me
  bool followActive;
  uint8_t followSpeed;
  
  // Scansione 360°
  bool scanRequested;         // Flag: avvia scansione
  bool scanInProgress;        // Scansione in corso
  bool scanCancelRequested;    // Arresto richiesto
  float scanData[36];         // Distanze ogni 10° (36 punti)
  float scanAngles[36];       // Angoli reali (da IMU)
  uint8_t scanPoints;         // Punti raccolti
  bool scanComplete;          // Scansione completata, dati pronti
  float scanStartYaw;         // Yaw iniziale dalla IMU
};

volatile UltrasonicState usState = {};
// Yaw sign for a physical right turn depends on IMU mounting.
static volatile int usRightYawSign = 0;
static const char* usScanStopReason = "scan_interrupted";
SemaphoreHandle_t usMutex;

// Heading (yaw) integrato dal giroscopio — aggiornato nel task sensori
volatile float imuYawDeg = 0.0f;
// Stati hardware usati dall'autodiagnostica (inizializzazione + letture valide).
volatile bool diagBmpInitOk = false, diagImuInitOk = false, diagUsInitOk = false;
volatile bool diagMicInitOk = false, diagDisplayInitOk = false;
volatile bool diagBootPending = true;
volatile uint32_t diagLastMicSampleMs = 0, diagLastImuSampleMs = 0, diagLastBmpSampleMs = 0;
volatile uint32_t diagLastUsSampleMs = 0;
volatile float diagMicRms = 0.0f;


// ─── TTS con struct che include lunghezza ──────────────────────
typedef struct {
  uint8_t* data;
  size_t   length;
} TtsChunk;

#define TTS_QUEUE_SIZE 64
QueueHandle_t ttsQueue;

// Flag per segnale fine TTS dal server
volatile bool ttsEndReceived = false;
volatile bool ttsPlaying     = false;
// Rimane attivo fino allo svuotamento della coda e del DMA dello speaker.
volatile bool speechPlaybackActive = false;

// ─── Coda per invio audio thread-safe ───────────────────────────────
typedef struct {
  uint8_t  data[I2S_DMA_BUF_LEN * sizeof(int16_t)];  // max 1024 byte
  size_t   length;
} AudioOutChunk;

#define AUDIO_OUT_QUEUE_SIZE 16
QueueHandle_t audioOutQueue;

// Coda per messaggi di testo da inviare via wsAudio (es. end_of_speech)
#define TEXT_OUT_QUEUE_SIZE 4
#define TEXT_OUT_MAX_LEN    64
typedef struct {
  char text[TEXT_OUT_MAX_LEN];
} TextOutMsg;

QueueHandle_t textOutQueue;

// Task handles
TaskHandle_t taskMicHandle    = NULL;
TaskHandle_t taskSpeakerHandle = NULL;
TaskHandle_t taskStatusHandle  = NULL;
TaskHandle_t taskDisplayHandle = NULL;
TaskHandle_t taskSensorsHandle = NULL;
TaskHandle_t taskUltrasonicHandle = NULL;


// ─── CODA COMANDI ────────────────────────────────────────────────────────────
// I comandi vengono accodati dal callback WS e processati in un task dedicato
// Questo evita che handleCommand() blocchi il loop WebSocket

#define CMD_QUEUE_SIZE    16
#define CMD_MAX_LEN      512

typedef struct {
  char json[CMD_MAX_LEN];
} CmdMsg;

QueueHandle_t cmdQueue;
TaskHandle_t taskCmdHandle = NULL;

// Tutti gli invii sul WebSocket dei comandi passano dal loop principale,
// lo stesso contesto che chiama wsCmd.loop(). Le notifiche di controllo
// hanno una coda separata dai report sostituibili (sensori e punti scansione).
#define CMD_OUT_PRIORITY_QUEUE_SIZE   16
#define CMD_OUT_TELEMETRY_QUEUE_SIZE   8
#define CMD_OUT_MAX_LEN             1536
#define CMD_OUT_SENDS_PER_LOOP         8
#define CMD_OUT_POOL_SIZE (CMD_OUT_PRIORITY_QUEUE_SIZE + CMD_OUT_TELEMETRY_QUEUE_SIZE)

typedef struct {
  size_t length;
  char payload[CMD_OUT_MAX_LEN + 1];
} CmdOutMessage;

static_assert(CMD_OUT_POOL_SIZE * sizeof(CmdOutMessage) <= 40 * 1024,
              "WebSocket output pool exceeds the 40 KiB RAM budget");

QueueHandle_t cmdOutPriorityQueue = NULL;
QueueHandle_t cmdOutTelemetryQueue = NULL;
QueueHandle_t cmdOutFreeQueue = NULL;
static CmdOutMessage cmdOutMessagePool[CMD_OUT_POOL_SIZE];

static bool enqueueCmdMessageTo(const char* payload, size_t length,
                                QueueHandle_t queue, bool reportFailure) {
  if (!payload || length == 0 || length > CMD_OUT_MAX_LEN || queue == NULL) {
    if (reportFailure) {
      Serial.println("[WS Cmd] Messaggio non accodato: payload o coda non validi.");
    }
    return false;
  }

  CmdOutMessage* message = NULL;
  if (cmdOutFreeQueue == NULL ||
      xQueueReceive(cmdOutFreeQueue, &message, 0) != pdTRUE || !message) {
    if (reportFailure) {
      Serial.println("[WS Cmd] Pool invii pieno: messaggio di controllo perso.");
    }
    return false;
  }

  message->length = length;
  memcpy(message->payload, payload, length);
  message->payload[length] = '\0';

  if (xQueueSend(queue, &message, 0) != pdTRUE) {
    xQueueSend(cmdOutFreeQueue, &message, 0);
    if (reportFailure) {
      Serial.println("[WS Cmd] Coda di controllo piena: messaggio perso.");
    }
    return false;
  }
  return true;
}

static bool enqueueCmdMessage(const char* payload) {
  if (!payload) return false;
  const size_t length = strnlen(payload, CMD_OUT_MAX_LEN + 1);
  if (length == 0 || length > CMD_OUT_MAX_LEN) {
    Serial.println("[WS Cmd] Messaggio di controllo troppo lungo o vuoto.");
    return false;
  }
  return enqueueCmdMessageTo(payload, length, cmdOutPriorityQueue, true);
}

static bool enqueueCmdTelemetry(const char* payload, size_t length = 0) {
  if (!payload) return false;
  if (length == 0) {
    length = strnlen(payload, CMD_OUT_MAX_LEN + 1);
  }
  if (length == 0 || length > CMD_OUT_MAX_LEN) return false;
  // La telemetria è sacrificabile: se il robot sta inviando più velocemente
  // di quanto la rete riesca a smaltire, scartiamo il report nuovo senza
  // bloccare il task che lo ha prodotto.
  return enqueueCmdMessageTo(payload, length, cmdOutTelemetryQueue, false);
}

static bool appendScanPoint(char* payload, size_t capacity, size_t& used,
                            float angle, float distance, bool isLast) {
  if (!payload || used >= capacity) return false;
  const size_t remaining = capacity - used;
  const int written = snprintf(payload + used, remaining,
                               "{\"a\":%.1f,\"d\":%.1f}%s",
                               angle, distance, isLast ? "" : ",");
  if (written < 0 || static_cast<size_t>(written) >= remaining) return false;
  used += static_cast<size_t>(written);
  return true;
}

static bool sendOneCmdMessage(QueueHandle_t queue) {
  CmdOutMessage* message = NULL;
  if (queue == NULL || xQueueReceive(queue, &message, 0) != pdTRUE) {
    return false;
  }
  if (message) {
    if (wsCmdConnected) {
      wsCmd.sendTXT((uint8_t*)message->payload, message->length);
    }
    xQueueSend(cmdOutFreeQueue, &message, 0);
  }
  return true;
}

static void drainCmdOutQueues() {
  if (!wsCmdConnected) {
    while (sendOneCmdMessage(cmdOutPriorityQueue)) {}
    while (sendOneCmdMessage(cmdOutTelemetryQueue)) {}
    return;
  }

  // Priorità a ACK e notifiche di controllo; limita il lavoro per iterazione
  // così wsAudio.loop(), OTA e watchdog del loop continuano a essere serviti.
  for (uint8_t sent = 0; sent < CMD_OUT_SENDS_PER_LOOP; ++sent) {
    if (!sendOneCmdMessage(cmdOutPriorityQueue) &&
        !sendOneCmdMessage(cmdOutTelemetryQueue)) {
      break;
    }
  }
}



// ─── STATO MOTORI ────────────────────────────────────────────────────────────
volatile bool motorsRunning = false;
volatile uint32_t motorStopTime = 0;  // millis() a cui fermare (0 = no timeout)
const char* volatile lastWatchdogStop = "none";
volatile int16_t motorSpeedLeft = 0;
volatile int16_t motorSpeedRight = 0;
bool motorPwmAttached[4] = {false, false, false, false};

// Direzione corrente motori (per anticollisione intelligente)
enum MotorDirection { MOT_DIR_STOP, MOT_DIR_FORWARD, MOT_DIR_BACKWARD, MOT_DIR_TURN };
volatile MotorDirection motorDirection = MOT_DIR_STOP;
const char* motorDirectionName(MotorDirection direction);

// Bumper state
volatile bool bumperLeftHit  = false;
volatile bool bumperRightHit = false;
volatile bool bumperRecoveryActive = false;
volatile uint32_t lastBumperLeftMs  = 0;
volatile uint32_t lastBumperRightMs = 0;

// Task handle
TaskHandle_t taskMotorHandle  = NULL;
TaskHandle_t taskBumperHandle = NULL;



// ─── PROTOTIPI ───────────────────────────────────────────────────────────────
void setupWiFi();
void setupOTA();
void setupI2S_Mic();
void setupI2S_Speaker();
void setupNeoPixel();
void setupWebSockets();
void setupSensors();
void setupMotors();
void setupBumpers();
void setupUltrasonic();

void taskSensors(void* param);
void taskMic(void* param);
void taskSpeaker(void* param);
void taskStatusLed(void* param);
void taskCommandProcessor(void* param);
void taskMotorWatchdog(void* param);
void taskBumperMonitor(void* param);
void taskDisplay(void* param);
void taskUltrasonic(void* param);
void runDiagnostics();
void sendRobotTwinState();

void handleCommand(const char* json);
int16_t computeRMS(int16_t* samples, size_t count);
void flushTtsQueue();

void setLedColor(uint8_t r, uint8_t g, uint8_t b);
void setLedEffect(const char* effect);
void motorSetLeft(int16_t speed);
void motorSetRight(int16_t speed);
void motorStop();
void motorForward(uint8_t speed);
void motorBackward(uint8_t speed);
void motorTurnLeft(uint8_t speed);
void motorTurnRight(uint8_t speed);
float usReadDistanceCm();
float usReadMedianCm(uint8_t samples);
void usAnticollisionCheck(float distCm);
void usFollowMeLogic(float distCm);
void usScan360();


void wsAudioEvent(WStype_t type, uint8_t* payload, size_t length);
void wsCmdEvent(WStype_t type, uint8_t* payload, size_t length);

EyeExpression parseExpression(const char* str);

#include "exploration.h"



// ─── SETUP ───────────────────────────────────────────────────────────────────
void setup() {
  Serial.begin(115200);
  robotStartupEventSent = false;
  delay(500);
  Serial.println("\n[ROBOT] Avvio...");

  // Crea mutex
  stateMutex = xSemaphoreCreateMutex();

  setupMotors();

  setupNeoPixel();
  setLedColor(10, 0, 20); // viola: boot

  setupBumpers();
  
  setupI2S_Mic();
  setupI2S_Speaker();

  setupSensors();    // Wire.begin(17, 18) — bus 0, 400kHz
  setupUltrasonic(); // Wire1_US.begin(9, 10) — bus 1, 100kHz
  exploreMutex = xSemaphoreCreateMutex();


  #if (configUSE_TRACE_FACILITY == 1) && (configGENERATE_RUN_TIME_STATS == 1)
    Serial.println("[SYS] Statistiche CPU disponibili.");
  #else
    Serial.println("[SYS] Statistiche CPU NON disponibili: cpu0/cpu1 = -1.");
  #endif



  // Avvia il display prima delle connessioni, così la schermata di boot è visibile.
  if (!display.begin()) {
    diagDisplayInitOk = false;
    Serial.println("[SETUP] ERRORE: Display non trovato!");
  } else {
    diagDisplayInitOk = true;
    display.showStartup();
    xTaskCreatePinnedToCore(taskDisplay, "DispTask", 8192, NULL, 2, &taskDisplayHandle, 0);
  }

  setupWiFi();
  display.setStartupPhase(STARTUP_SERVER);
  setupOTA();

  // La coda contiene PUNTATORI a TtsChunk, non blocchi da 1024 byte
  ttsQueue = xQueueCreate(TTS_QUEUE_SIZE, sizeof(TtsChunk));

  // Code per comunicazione thread-safe con WebSocket
  audioOutQueue = xQueueCreate(AUDIO_OUT_QUEUE_SIZE, sizeof(AudioOutChunk));
  textOutQueue  = xQueueCreate(TEXT_OUT_QUEUE_SIZE, sizeof(TextOutMsg));
  
  // Coda per gestione comandi multipli
  cmdQueue      = xQueueCreate(CMD_QUEUE_SIZE, sizeof(CmdMsg));

  // Code e pool preallocato per serializzare gli invii wsCmd dal loop.
  cmdOutPriorityQueue = xQueueCreate(CMD_OUT_PRIORITY_QUEUE_SIZE, sizeof(CmdOutMessage*));
  cmdOutTelemetryQueue = xQueueCreate(CMD_OUT_TELEMETRY_QUEUE_SIZE, sizeof(CmdOutMessage*));
  cmdOutFreeQueue = xQueueCreate(CMD_OUT_POOL_SIZE, sizeof(CmdOutMessage*));
  if (!cmdOutPriorityQueue || !cmdOutTelemetryQueue || !cmdOutFreeQueue) {
    Serial.println("[SETUP] ERRORE: impossibile creare le code WebSocket cmd.");
  } else {
    for (size_t i = 0; i < CMD_OUT_POOL_SIZE; ++i) {
      CmdOutMessage* message = &cmdOutMessagePool[i];
      xQueueSend(cmdOutFreeQueue, &message, 0);
    }
  }

  // Avvia i WebSocket dopo aver creato le code usate dai rispettivi task.
  setupWebSockets();

  // Task FreeRTOS
  xTaskCreatePinnedToCore(taskMic,       "MicTask",    8192, NULL, 5, &taskMicHandle,     1);
  xTaskCreatePinnedToCore(taskSpeaker,   "SpkTask",    8192, NULL, 4, &taskSpeakerHandle,  1);
  xTaskCreatePinnedToCore(taskStatusLed, "LedTask",    4096, NULL, 1, &taskStatusHandle,   0);
  xTaskCreatePinnedToCore(taskMotorWatchdog, "MotTask",  4096, NULL, 3, &taskMotorHandle,  0);
  xTaskCreatePinnedToCore(taskBumperMonitor, "BumpTask", 4096, NULL, 6, &taskBumperHandle, 0);
  xTaskCreatePinnedToCore(taskCommandProcessor, "CmdTask",  8192, NULL, 7, &taskCmdHandle,      0);
  xTaskCreatePinnedToCore(taskSensors, "SensTask", 4096, NULL, 2, &taskSensorsHandle, 0);
  xTaskCreatePinnedToCore(taskUltrasonic, "USTask", 8192, NULL, 5, &taskUltrasonicHandle, 0);

  setLedColor(0, 5, 0); // verde: pronto
  delay(2000);
  Serial.println("[ROBOT] Pronto.");
}

// ─── LOOP PRINCIPALE ─────────────────────────────────────────────────────────
void loop() {
  wsAudio.loop();
  wsCmd.loop();
  ArduinoOTA.handle();

  // Avvia il report automatico solo dopo aver ricevuto campioni reali da tutti
  // i task; così un Wi-Fi/server lento non produce un falso ERRORE al boot.
  if (diagBootPending && diagLastMicSampleMs && diagLastImuSampleMs &&
      diagLastBmpSampleMs && diagLastUsSampleMs) {
    diagBootPending = false;
    runDiagnostics();
  }

  // Invia audio dalla coda (thread-safe)
  // wsAudio.sendBIN() viene chiamato SOLO qui, nello stesso contesto di wsAudio.loop()
  AudioOutChunk aoc;
  while (xQueueReceive(audioOutQueue, &aoc, 0) == pdTRUE) {
    if (wsAudioConnected) {
      wsAudio.sendBIN(aoc.data, aoc.length);
    }
  }

  // Invia messaggi di testo dalla coda (es. end_of_speech)
  TextOutMsg tom;
  while (xQueueReceive(textOutQueue, &tom, 0) == pdTRUE) {
    if (wsAudioConnected) {
      wsAudio.sendTXT(tom.text);
    }
  }

  drainCmdOutQueues();

  delay(1);
}

// ─── WIFI ────────────────────────────────────────────────────────────────────
void setupWiFi() {
  Serial.printf("[WiFi] Connessione a %s...\n", wifi_ssid);
  WiFi.mode(WIFI_STA);
  WiFi.begin(wifi_ssid, wifi_pass);
  uint8_t attempts = 0;
  while (WiFi.status() != WL_CONNECTED && attempts < 30) {
    delay(500);
    Serial.print(".");
    attempts++;
  }
  if (WiFi.status() == WL_CONNECTED) {
    Serial.printf("\n[WiFi] Connesso! IP: %s\n", WiFi.localIP().toString().c_str());
  } else {
    Serial.println("\n[WiFi] ERRORE connessione!");
  }
}

// ─── OTA ─────────────────────────────────────────────────────────────────────
void setupOTA() {
  ArduinoOTA.setHostname("robot-esp32s3");
  ArduinoOTA.setPassword("admin123");
  ArduinoOTA.onStart([]() {
    Serial.println("[OTA] Avvio aggiornamento...");
    setLedColor(20, 10, 0);

    // Disconnetti i WebSocket per liberare risorse di rete
    wsAudio.disconnect();
    wsCmd.disconnect();
    wsAudioConnected = false;
    wsCmdConnected = false;


    
    // Sospensione dei task FreeRTOS per evitare crash durante la scrittura in flash
    if (taskMicHandle != NULL) vTaskSuspend(taskMicHandle);
    if (taskSpeakerHandle != NULL) vTaskSuspend(taskSpeakerHandle);
    if (taskStatusHandle != NULL) vTaskSuspend(taskStatusHandle);
    if (taskMotorHandle != NULL) vTaskSuspend(taskMotorHandle);
    if (taskBumperHandle != NULL) vTaskSuspend(taskBumperHandle);
    if (taskCmdHandle != NULL) vTaskSuspend(taskCmdHandle);
    if (taskDisplayHandle != NULL) vTaskSuspend(taskDisplayHandle);
    if (taskSensorsHandle != NULL) vTaskSuspend(taskSensorsHandle);
    if (taskUltrasonicHandle != NULL) vTaskSuspend(taskUltrasonicHandle);


  });
  ArduinoOTA.onEnd([]() {
    Serial.println("[OTA] Completato!");
  });
  ArduinoOTA.onError([](ota_error_t error) {
    Serial.printf("[OTA] Errore: %u\n", error);
  });
  ArduinoOTA.begin();
  Serial.println("[OTA] Pronto.");
}

// ─── I2S MICROFONO ───────────────────────────────────────────────────────────
void setupI2S_Mic() {
  i2s_config_t cfg = {
    .mode                 = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_RX),
    .sample_rate          = SAMPLE_RATE,
    .bits_per_sample      = I2S_BITS_PER_SAMPLE_32BIT, // INMP441 → 32bit, sample in MSB
    .channel_format       = I2S_CHANNEL_FMT_ONLY_LEFT,
    .communication_format = I2S_COMM_FORMAT_STAND_I2S,
    .intr_alloc_flags     = ESP_INTR_FLAG_LEVEL1,
    .dma_buf_count        = I2S_DMA_BUF_COUNT,
    .dma_buf_len          = I2S_DMA_BUF_LEN,
    .use_apll             = false,
    .tx_desc_auto_clear   = false,
    .fixed_mclk           = 0
  };
  i2s_pin_config_t pins = {
    .mck_io_num   = I2S_PIN_NO_CHANGE,
    .bck_io_num   = I2S_MIC_SCK,
    .ws_io_num    = I2S_MIC_WS,
    .data_out_num = I2S_PIN_NO_CHANGE,
    .data_in_num  = I2S_MIC_SD
  };
  esp_err_t installErr = i2s_driver_install(I2S_MIC_PORT, &cfg, 0, NULL);
  esp_err_t pinErr = (installErr == ESP_OK) ? i2s_set_pin(I2S_MIC_PORT, &pins) : installErr;
  diagMicInitOk = (installErr == ESP_OK && pinErr == ESP_OK);
  i2s_zero_dma_buffer(I2S_MIC_PORT);
  Serial.printf("[I2S] Microfono %s.\n", diagMicInitOk ? "pronto" : "ERRORE init");
}

// ─── I2S SPEAKER ─────────────────────────────────────────────────────────────
void setupI2S_Speaker() {
  i2s_config_t cfg = {
    .mode                 = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_TX),
    .sample_rate          = 22050,
    .bits_per_sample      = I2S_BITS_PER_SAMPLE_16BIT,
    .channel_format       = I2S_CHANNEL_FMT_ONLY_LEFT,
    .communication_format = I2S_COMM_FORMAT_STAND_I2S,
    .intr_alloc_flags     = ESP_INTR_FLAG_LEVEL1,
    .dma_buf_count        = I2S_DMA_BUF_COUNT,
    .dma_buf_len          = 256,
    .use_apll             = false,
    .tx_desc_auto_clear   = true,
    .fixed_mclk           = 0
  };
  i2s_pin_config_t pins = {
    .mck_io_num   = I2S_PIN_NO_CHANGE,
    .bck_io_num   = I2S_SPK_BCLK,
    .ws_io_num    = I2S_SPK_LRC,
    .data_out_num = I2S_SPK_DIN,
    .data_in_num  = I2S_PIN_NO_CHANGE
  };
  pinMode(I2S_SPK_SD, OUTPUT);
  digitalWrite(I2S_SPK_SD, LOW);

  i2s_driver_install(I2S_SPK_PORT, &cfg, 0, NULL);
  i2s_set_pin(I2S_SPK_PORT, &pins);
  Serial.println("[I2S] Speaker pronto.");
}

// ─── NEOPIXEL ────────────────────────────────────────────────────────────────
void setupNeoPixel() {
  strip.begin();
  strip.setBrightness(40);
  strip.show();
}

void setLedColor(uint8_t r, uint8_t g, uint8_t b) {
  for (int i = 0; i < NEOPIXEL_COUNT; i++)
    strip.setPixelColor(i, strip.Color(r, g, b));
  strip.show();
}

// Imposta un colore uniforme su una zona della catena NeoPixel.
void setLedZoneColor(uint8_t start, uint8_t count, uint8_t r, uint8_t g, uint8_t b) {
  if (start >= NEOPIXEL_COUNT) return;
  uint8_t end = min((int)NEOPIXEL_COUNT, (int)start + count);
  for (uint8_t i = start; i < end; i++) {
    strip.setPixelColor(i, strip.Color(r, g, b));
  }
  strip.show();
}


// duration_ms: 0 = permanente, assente = 60 s
uint32_t ledDurationParam(JsonVariantConst params) {
  return params["duration_ms"] | (uint32_t)LED_OVERRIDE_DURATION_MS;
}

void armLedOverride(uint32_t durationMs) {
  userLedPermanent = (durationMs == 0);
  userLedOverrideUntil = millis() + (durationMs ? durationMs : LED_OVERRIDE_DURATION_MS);
  userLedOverride = true;
}

// Flash di sicurezza: sempre temporaneo, interrompe qualsiasi effetto
void ledFlash(uint8_t r, uint8_t g, uint8_t b, uint32_t ms) {
  ledEffect = LED_FX_NONE;
  userLedPermanent = false;
  userLedOverrideUntil = millis() + ms;
  userLedOverride = true;
  setLedColor(r, g, b);
}

LedEffect parseLedEffect(const char* s) {
  if (!s) return LED_FX_NONE;
  if (strcmp(s, "rainbow") == 0) return LED_FX_RAINBOW;
  if (strcmp(s, "breathe") == 0) return LED_FX_BREATHE;
  if (strcmp(s, "scanner") == 0) return LED_FX_SCANNER;
  if (strcmp(s, "blink")   == 0) return LED_FX_BLINK;
  return LED_FX_NONE;
}

const char* ledEffectName(LedEffect e) {
  switch (e) {
    case LED_FX_RAINBOW: return "rainbow";
    case LED_FX_BREATHE: return "breathe";
    case LED_FX_SCANNER: return "scanner";
    case LED_FX_BLINK:   return "blink";
    case LED_FX_PATTERN: return "pattern";
    default:             return "none";
  }
}

// Disegna un frame dell'effetto attivo
void renderLedEffect() {
  const uint32_t now = millis();
  const uint8_t spd = ledFxSpeed;
  const uint8_t r = ledFxR, g = ledFxG, b = ledFxB;

  switch (ledEffect) {
    case LED_FX_RAINBOW: {
      const uint16_t offset = (uint16_t)(now * spd * 2);
      for (uint16_t i = 0; i < NEOPIXEL_COUNT; i++) {
        const uint16_t hue = offset + (uint32_t)i * 65535UL / NEOPIXEL_COUNT;
        strip.setPixelColor(i, strip.ColorHSV(hue, 255, 255));
      }
      break;
    }
    case LED_FX_BREATHE: {
      const float k = 0.5f - 0.5f * cosf(now * 0.0006f * spd);
      for (uint16_t i = 0; i < NEOPIXEL_COUNT; i++)
        strip.setPixelColor(i, strip.Color(r * k, g * k, b * k));
      break;
    }
    case LED_FX_SCANNER: {
      const uint32_t span = (NEOPIXEL_COUNT - 1) * 2;
      int pos = (int)((now * spd / 250) % span);
      if (pos >= NEOPIXEL_COUNT) pos = span - pos;
      for (int i = 0; i < NEOPIXEL_COUNT; i++) {
        const int d = abs(i - pos);
        const float k = d == 0 ? 1.0f : d == 1 ? 0.3f : d == 2 ? 0.08f : 0.0f;
        strip.setPixelColor(i, strip.Color(r * k, g * k, b * k));
      }
      break;
    }
    case LED_FX_BLINK: {
      const bool on = ((now * spd / 2500) % 2) == 0;
      for (uint16_t i = 0; i < NEOPIXEL_COUNT; i++)
        strip.setPixelColor(i, on ? strip.Color(r, g, b) : 0);
      break;
    }
    case LED_FX_PATTERN: {
      const uint8_t n = ledPatternCount;
      if (n == 0) return;
      const uint32_t step = (now - ledPatternStartMs) / ledPatternFrameMs;
      const uint8_t f = ledPatternLoop ? (step % n) : (uint8_t)min(step, (uint32_t)(n - 1));
      for (uint16_t i = 0; i < NEOPIXEL_COUNT; i++) {
        const uint8_t p = ledPatternFrames[f][i];
        strip.setPixelColor(i, p < ledPaletteCount ? ledPalette[p] : 0);
      }
      break;
    }
    default:
      return;   // colore statico: non toccare la catena
  }
  strip.show();
}



const char* robotStateName(RobotState state) {
  switch (state) {
    case IDLE: return "idle";
    case LISTENING: return "listening";
    case PROCESSING: return "processing";
    case SPEAKING: return "speaking";
    case PLAYING_MUSIC: return "playing_music";
    default: return "unknown";
  }
}

const char* motorDirectionName(MotorDirection direction) {
  switch (direction) {
    case MOT_DIR_FORWARD: return "forward";
    case MOT_DIR_BACKWARD: return "backward";
    case MOT_DIR_TURN: return "turn";
    default: return "stop";
  }
}

const char* displayModeName(DisplayMode mode) {
  switch (mode) {
    case DMODE_TEXT: return "text";
    case DMODE_ICON: return "icon";
    case DMODE_PROGRESS: return "progress";
    case DMODE_CUSTOM_GFX: return "custom_gfx";
    case DMODE_SPLIT: return "split";
    case DMODE_STARTUP: return "startup";
    case DMODE_MUSIC: return "music";
    default: return "eyes";
  }
}

const char* eyeExpressionName(EyeExpression expression) {
  static const char* names[] = {
    "neutral", "happy", "sad", "angry", "surprised", "sleepy",
    "thinking", "love", "wink", "skeptical", "excited", "confused",
    "blink"
  };
  const uint8_t index = static_cast<uint8_t>(expression);
  return index < (sizeof(names) / sizeof(names[0])) ? names[index] : "neutral";
}

const char* lookDirectionName(LookDirection direction) {
  switch (direction) {
    case LOOK_LEFT: return "left";
    case LOOK_RIGHT: return "right";
    case LOOK_UP: return "up";
    case LOOK_DOWN: return "down";
    default: return "center";
  }
}


// ─── STATISTICHE SISTEMA (CPU / RAM) ─────────────────────────────────────────
#ifndef configRUN_TIME_COUNTER_TYPE
#define configRUN_TIME_COUNTER_TYPE uint32_t
#endif
#define CPU_STATS_MAX_TASKS 32   // ~22 task attivi (9 tuoi + sistema/WiFi), margine ok

static int cpuLoadPct[2] = {-1, -1};   // -1 = non disponibile → "N/D" in dashboard

// Chiamata ogni ~1 s da sendRobotTwinState(): calcola il carico per core
// come complemento del tempo passato nei task IDLE0 / IDLE1.
void sampleCpuLoad() {
#if (configUSE_TRACE_FACILITY == 1) && (configGENERATE_RUN_TIME_STATS == 1)
  static TaskStatus_t tasks[CPU_STATS_MAX_TASKS];       // static: fuori dallo stack di SensTask
  static configRUN_TIME_COUNTER_TYPE prevTotal = 0;
  static configRUN_TIME_COUNTER_TYPE prevIdle[2] = {0, 0};

  configRUN_TIME_COUNTER_TYPE total = 0;
  configRUN_TIME_COUNTER_TYPE idle[2] = {0, 0};

  UBaseType_t n = uxTaskGetSystemState(tasks, CPU_STATS_MAX_TASKS, &total);
  if (n == 0) return;   // array troppo piccolo: aumenta CPU_STATS_MAX_TASKS

  for (UBaseType_t i = 0; i < n; i++) {
    const char* name = tasks[i].pcTaskName;
    if (strncmp(name, "IDLE", 4) == 0) {
      int core = (name[strlen(name) - 1] == '1') ? 1 : 0;   // "IDLE0" / "IDLE1"
      idle[core] += tasks[i].ulRunTimeCounter;
    }
  }

  configRUN_TIME_COUNTER_TYPE dTotal = total - prevTotal;   // unsigned: gestisce l'overflow
  if (prevTotal != 0 && dTotal > 0) {
    for (int c = 0; c < 2; c++) {
      float idleFrac = (float)(idle[c] - prevIdle[c]) / (float)dTotal;
      cpuLoadPct[c] = (int)roundf(constrain(100.0f * (1.0f - idleFrac), 0.0f, 100.0f));
    }
  }
  prevTotal = total;
  prevIdle[0] = idle[0];
  prevIdle[1] = idle[1];
#endif
}


void sendRobotTwinState() {
  if (!wsCmdConnected) return;

  JsonDocument doc;
  doc["event"] = "robot_state";
  doc["uptime_ms"] = millis();
  doc["free_heap"] = ESP.getFreeHeap();
  doc["wifi_rssi"] = WiFi.status() == WL_CONNECTED ? WiFi.RSSI() : 0;
  doc["led_brightness"] = strip.getBrightness();
  doc["led_effect"] = ledEffectName(ledEffect);
  doc["led_override"] = (bool)userLedOverride;
  doc["led_permanent"] = (bool)userLedPermanent;
  const int32_t ledRem = (userLedOverride && !userLedPermanent)
      ? (int32_t)(userLedOverrideUntil - millis()) : 0;
  doc["led_override_ms"] = ledRem > 0 ? ledRem : 0;
  doc["state"] = robotStateName(getState());

  sampleCpuLoad();
  JsonObject sys = doc["sys"].to<JsonObject>();
  sys["cpu0"]        = cpuLoadPct[0];
  sys["cpu1"]        = cpuLoadPct[1];
  sys["ram_total"]   = heap_caps_get_total_size(MALLOC_CAP_INTERNAL);
  sys["ram_free"]    = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
  sys["ram_min"]     = heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL);
  sys["ram_largest"] = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
  sys["psram_total"] = heap_caps_get_total_size(MALLOC_CAP_SPIRAM);
  sys["psram_free"]  = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);


  JsonArray leds = doc["leds"].to<JsonArray>();
  for (uint8_t i = 0; i < NEOPIXEL_COUNT; i++) {
    const uint32_t color = strip.getPixelColor(i);
    JsonObject led = leds.add<JsonObject>();
    led["r"] = (color >> 16) & 0xFF;
    led["g"] = (color >> 8) & 0xFF;
    led["b"] = color & 0xFF;
  }

  JsonObject motors = doc["motors"].to<JsonObject>();
  motors["left_speed"] = motorSpeedLeft;
  motors["right_speed"] = motorSpeedRight;
  motors["running"] = motorsRunning;
  motors["direction"] = motorDirectionName(motorDirection);
  const uint32_t stopTime = motorStopTime;
  const int32_t remaining = stopTime ? static_cast<int32_t>(stopTime - millis()) : 0;
  motors["has_timeout"] = stopTime != 0;
  motors["stop_in_ms"] = remaining > 0 ? remaining : 0;

  JsonObject screen = doc["display"].to<JsonObject>();
  xSemaphoreTake(display.mutex, portMAX_DELAY);
  screen["mode"] = displayModeName(display.state.mode);
  screen["expression"] = eyeExpressionName(display.state.expression);
  screen["look"] = lookDirectionName(display.state.lookDir);
  screen["line1"] = display.state.textLine1;
  screen["line2"] = display.state.textLine2;
  screen["line3"] = display.state.textLine3;
  screen["line4"] = display.state.textLine4;
  screen["text_size"] = display.state.textSize;
  screen["icon_id"] = display.state.iconId;
  screen["icon_text"] = display.state.iconText;
  screen["progress"] = display.state.progressPercent;
  screen["progress_label"] = display.state.progressLabel;
  xSemaphoreGive(display.mutex);

  // Display text can contain four full lines; keep the buffer out of the
  // 4 KB sensor-task stack to avoid a task stack overflow.
  static char payload[1536];
  const size_t needed = measureJson(doc);
  if (needed >= sizeof(payload)) {
    Serial.printf("[TWIN] Snapshot troppo grande (%u byte), scartato.\n", (unsigned)needed);
    return;
  }
  const size_t length = serializeJson(doc, payload, sizeof(payload));
  enqueueCmdTelemetry(payload, length);
}



// ─── SETUP MOTORI ────────────────────────────────────────────────────────────
void setupMotors() {
  // Configura i 4 canali PWM con LEDC
  motorPwmAttached[0] = ledcAttach(MOT_L_IN1, PWM_FREQ, PWM_RESOLUTION);
  motorPwmAttached[1] = ledcAttach(MOT_L_IN2, PWM_FREQ, PWM_RESOLUTION);
  motorPwmAttached[2] = ledcAttach(MOT_R_IN1, PWM_FREQ, PWM_RESOLUTION);
  motorPwmAttached[3] = ledcAttach(MOT_R_IN2, PWM_FREQ, PWM_RESOLUTION);

  // Tutto fermo
  motorStop();
  Serial.println("[MOT] Motori pronti.");
}

// ─── SETUP BUMPER ────────────────────────────────────────────────────────────
void setupBumpers() {
  pinMode(BUMPER_LEFT_PIN, INPUT_PULLDOWN);
  pinMode(BUMPER_RIGHT_PIN, INPUT_PULLDOWN);
  Serial.println("[BUMP] Bumper pronti (pulldown interno) .");
}

// ─── SETUP ULTRASUONI ────────────────────────────────────────────────────────
void setupUltrasonic() {
  // Inizializza secondo bus I2C dedicato agli ultrasuoni
  Wire1_US.begin(I2C2_SDA, I2C2_SCL, I2C2_FREQ);
  
  // Verifica presenza sensore
  Wire1_US.beginTransmission(US_I2C_ADDR);
  uint8_t err = Wire1_US.endTransmission();
  
  if (err == 0) {
    diagUsInitOk = true;
    Serial.println("[US] RCWL-9620 trovato su I2C bus 1 (0x57, 100kHz).");
  } else {
    diagUsInitOk = false;
    Serial.printf("[US] WARN: sensore US non risponde (err=%d).\n", err);
  }
  
  usMutex = xSemaphoreCreateMutex();
  memset((void*)&usState, 0, sizeof(UltrasonicState));
  usState.mode = US_MODE_MONITOR;
  for (int i = 0; i < 36; i++) usState.scanData[i] = -1.0f;
  
  Serial.println("[US] Setup completato (bus I2C dedicato, GPIO 9/10, 100kHz).");
}

// ─── LETTURA DISTANZA (singola, non bloccante per il task) ───────────────────
float usReadDistanceCm() {
  // Invia comando di misura sul bus I2C dedicato
  Wire1_US.beginTransmission(US_I2C_ADDR);
  Wire1_US.write(US_CMD_START);
  uint8_t err = Wire1_US.endTransmission();
  
  if (err != 0) {
    return -1.0f;
  }
  
  // Attendi misura
  vTaskDelay(pdMS_TO_TICKS(US_MEASURE_DELAY_MS));
  
  // Leggi risultato
  Wire1_US.beginTransmission(US_I2C_ADDR);
  Wire1_US.write(US_REG_READ);
  Wire1_US.endTransmission(false);
  
  Wire1_US.requestFrom((uint8_t)US_I2C_ADDR, (uint8_t)3);
  
  if (Wire1_US.available() < 3) {
    return -1.0f;
  }
  
  uint32_t H = Wire1_US.read();
  uint32_t M = Wire1_US.read();
  uint32_t L = Wire1_US.read();
  uint32_t micrometers = (H << 16) | (M << 8) | L;
  
  float cm = micrometers / 10000.0f;
  
  if (cm < 2.0f || cm > US_MAX_DISTANCE_CM) {
    return -1.0f;
  }
  
  return cm;
}

// ─── LETTURA CON MEDIANA (più robusta) ───────────────────────────────────────
float usReadMedianCm(uint8_t samples) {
  float readings[samples];
  uint8_t validCount = 0;
  
  for (uint8_t i = 0; i < samples; i++) {
    float d = usReadDistanceCm();
    if (d > 0) {
      readings[validCount++] = d;
    }
    // Nessun delay extra necessario — usReadDistanceCm() ha già 120ms interni
  }
  
  if (validCount == 0) return -1.0f;
  
  // Bubble sort per mediana
  for (uint8_t i = 0; i < validCount - 1; i++) {
    for (uint8_t j = 0; j < validCount - i - 1; j++) {
      if (readings[j] > readings[j + 1]) {
        float tmp = readings[j];
        readings[j] = readings[j + 1];
        readings[j + 1] = tmp;
      }
    }
  }
  
  return readings[validCount / 2];
}

// ─── ANTICOLLISIONE ──────────────────────────────────────────────────────────
/*
 * Integra con i bumper: gli ultrasuoni fermano il robot PRIMA dell'impatto.
 * I bumper restano come ultima linea di difesa (contatto fisico).
 */
void usAnticollisionCheck(float distCm) {
  if (distCm < 0) return;  // Lettura non valida, non agire
  
  if (!motorsRunning || motorDirection != MOT_DIR_FORWARD) return;  // Motori fermi, niente da fare
  
  // Controlla solo se il robot sta andando AVANTI
  // (non bloccare retromarcia o rotazioni)
  // Leggiamo i registri PWM per capire la direzione
  // Semplificazione: usiamo un flag globale
  
  if (distCm <= US_ANTICOLLISION_CM) {
    // STOP IMMEDIATO — ostacolo troppo vicino
    Serial.printf("[US] ⚠️ ANTICOLLISIONE! Distanza: %.1f cm\n", distCm);
    motorStop();
    
    // Feedback visivo
    ledFlash(255, 50, 0, 2000);  // arancione
    
    // Notifica server
    if (wsCmdConnected) {
      char payload[128];
      snprintf(payload, sizeof(payload),
        "{\"event\":\"us_anticollision\",\"distance_cm\":%.1f}", distCm);
      enqueueCmdMessage(payload);
    }
    
    xSemaphoreTake(usMutex, portMAX_DELAY);
    usState.obstacleDetected = true;
    xSemaphoreGive(usMutex);
  } else if (distCm <= US_SLOWDOWN_CM) {
    // Zona di rallentamento — potremmo ridurre la velocità
    // Per ora solo segnalazione (il server può decidere)
    xSemaphoreTake(usMutex, portMAX_DELAY);
    usState.obstacleDetected = false;
    xSemaphoreGive(usMutex);
  } else {
    xSemaphoreTake(usMutex, portMAX_DELAY);
    usState.obstacleDetected = false;
    xSemaphoreGive(usMutex);
  }
}

// ─── FOLLOW-ME ───────────────────────────────────────────────────────────────
/*
 * Con un solo sensore frontale:
 *   - Se oggetto nel range target ± tolleranza → fermo
 *   - Se oggetto più lontano del target → avanti
 *   - Se oggetto più vicino del minimo → indietro
 *   - Se nessun oggetto rilevato → fermo (target perso)
 *
 * Limitazione: non può seguire lateralmente. Il server/LLM può integrare
 * con rotazioni periodiche per "cercare" il target.
 */
void usFollowMeLogic(float distCm) {
  if (distCm < 0 || distCm > US_FOLLOW_MAX_CM) {
    // Target perso
    if (motorsRunning) {
      motorStop();
      Serial.println("[US-FOLLOW] Target perso, stop.");
      if (wsCmdConnected) {
        enqueueCmdMessage("{\"event\":\"follow_target_lost\"}");
      }
    }
    return;
  }
  
  int speed = usState.followSpeed > 0 ? usState.followSpeed : US_FOLLOW_PWM_DEFAULT;
  speed = constrain(speed, US_FOLLOW_PWM_MIN, 255);
  
  if (distCm < US_FOLLOW_MIN_CM) {
    // Troppo vicino — indietreggia
    motorBackward(speed);
  } else if (distCm < (US_FOLLOW_TARGET_CM - US_FOLLOW_TOLERANCE)) {
    // Sotto il target — aumenta il PWM avvicinandosi al minimo
    int reversePwm = map(constrain((int)distCm, US_FOLLOW_MIN_CM,
                                  US_FOLLOW_TARGET_CM - US_FOLLOW_TOLERANCE),
                         US_FOLLOW_MIN_CM, US_FOLLOW_TARGET_CM - US_FOLLOW_TOLERANCE,
                         speed, US_FOLLOW_PWM_MIN);
    motorBackward(reversePwm);
  } else if (distCm > (US_FOLLOW_TARGET_CM + US_FOLLOW_TOLERANCE)) {
    // Oltre il target — avvicinati
    // Velocità proporzionale alla distanza
    uint8_t dynSpeed = map(constrain((int)distCm, US_FOLLOW_TARGET_CM + US_FOLLOW_TOLERANCE, US_FOLLOW_MAX_CM),
                           US_FOLLOW_TARGET_CM + US_FOLLOW_TOLERANCE, US_FOLLOW_MAX_CM,
                           US_FOLLOW_PWM_MIN, speed);
    motorForward(dynSpeed);
  } else {
    // Nel range — fermo
    if (motorsRunning) {
      motorStop();
    }
  }
}

// ─── SCANSIONE 360° ─────────────────────────────────────────────────────────
/*
 * Ruota il robot sul posto di 360° a step di US_SCAN_STEP_DEG,
 * leggendo la distanza ad ogni step.
 * Usa il giroscopio (imuYawDeg) per sapere l'angolo reale.
 *
 * NOTA: Questa funzione è BLOCCANTE per il task ultrasuoni.
 * Durante la scansione, l'anticollisione è sospesa.
 */
bool requestUsScan() {
  xSemaphoreTake(usMutex, portMAX_DELAY);
  bool accepted = !usState.scanRequested && !usState.scanInProgress;
  if (accepted) {
    usState.mode = US_MODE_MONITOR;
    usState.scanCancelRequested = false;
    usState.scanComplete = false;
    usState.scanRequested = true;
  }
  xSemaphoreGive(usMutex);
  return accepted;
}

bool cancelUsScan() {
  xSemaphoreTake(usMutex, portMAX_DELAY);
  bool active = usState.scanRequested || usState.scanInProgress;
  if (active) {
    usState.scanCancelRequested = true;
    motorStop();
  }
  xSemaphoreGive(usMutex);
  return active;
}

void usScan360() {

  // Ferma qualsiasi movimento in corso e notifica
  if (motorsRunning) {
      Serial.println("[US-SCAN] Motori in uso, fermo prima della scansione.");
      motorStop();
      if (wsCmdConnected) {
          enqueueCmdMessage("{\"event\":\"motor_preempted\",\"reason\":\"scan_360\"}");
      }
      vTaskDelay(pdMS_TO_TICKS(200)); // Attendi stabilizzazione
  }
  
  // Disabilita follow-me durante la scansione
  xSemaphoreTake(usMutex, portMAX_DELAY);
  bool wasFollowing = usState.followActive;
  usState.followActive = false;
  usState.scanInProgress = true;
  usState.scanComplete = false;
  usState.scanPoints = 0;
  xSemaphoreGive(usMutex);




  Serial.println("[US-SCAN] Avvio scansione 360°...");
  
  xSemaphoreTake(usMutex, portMAX_DELAY);
  usState.scanInProgress = true;
  usState.scanComplete = false;
  usState.scanPoints = 0;
  usState.scanStartYaw = imuYawDeg;
  xSemaphoreGive(usMutex);
  
  // Notifica server
  if (wsCmdConnected) {
    enqueueCmdMessage("{\"event\":\"scan_started\"}");
  }
  
  // Feedback display
  display.showText("Scansione", "360 gradi...", "", "", 1, 0);
  
  int totalSteps = 360 / US_SCAN_STEP_DEG;  // 36 step
  float startYaw = imuYawDeg;
  
  bool cancelled = false;
  const char* stopReason = "scan_interrupted";
  usRightYawSign = 0;
  for (int step = 0; step < totalSteps; step++) {
    xSemaphoreTake(usMutex, portMAX_DELAY);
    cancelled = usState.scanCancelRequested;
    xSemaphoreGive(usMutex);
    if (cancelled) break;
    // Angolo target per questo step
    float targetAngle = startYaw + (step * US_SCAN_STEP_DEG);
    // Normalizza a 0-360
    while (targetAngle >= 360.0f) targetAngle -= 360.0f;
    while (targetAngle < 0.0f) targetAngle += 360.0f;
    
    // Ruota fino all'angolo target
    float currentYaw = imuYawDeg;
    // float angleDiff = targetAngle - currentYaw;
    // // Normalizza differenza a -180..+180
    // while (angleDiff > 180.0f) angleDiff -= 360.0f;
    // while (angleDiff < -180.0f) angleDiff += 360.0f;
    
    if (step > 0) {
      // Direzione FISSA: ruotiamo SEMPRE a destra (senso orario).
      // La scansione procede di US_SCAN_STEP_DEG in senso crescente,
      // quindi non serve mai invertire: niente oscillazioni.
      float yawAtStepStart = imuYawDeg;
      xSemaphoreTake(usMutex, portMAX_DELAY);
      cancelled = usState.scanCancelRequested;
      if (!cancelled) {
        motorTurnRight(190);
        motorStopTime = millis() + 2000;
      }
      xSemaphoreGive(usMutex);
      if (cancelled) break;

      // Attendi di aver percorso US_SCAN_STEP_DEG gradi (con timeout)
      uint32_t rotStart = millis();
      bool reached = false;
      while (millis() - rotStart < 2000) {   // max 2s per step
          xSemaphoreTake(usMutex, portMAX_DELAY);
          cancelled = usState.scanCancelRequested || !wsCmdConnected;
          xSemaphoreGive(usMutex);
          if (cancelled) {
              if (!wsCmdConnected) stopReason = "connection_lost";
              break;
          }
          float travelled = imuYawDeg - yawAtStepStart;
          while (travelled < -180.0f) travelled += 360.0f;
          while (travelled > 180.0f) travelled -= 360.0f;
          if (fabsf(travelled) >= US_SCAN_STEP_DEG) {
              int sign = travelled > 0 ? 1 : -1;
              if (usRightYawSign == 0) usRightYawSign = sign;
              if (sign != usRightYawSign) {
                  cancelled = true;
                  stopReason = "yaw_inconsistent";
              } else {
                  reached = true;
              }
              break;
          }
          vTaskDelay(pdMS_TO_TICKS(10));
      }
      motorStop();
      if (!reached && !cancelled) {
        cancelled = true;
        stopReason = "rotation_timeout";
        Serial.printf("[US-SCAN] Rotation timeout at step %d, yaw %.1f -> %.1f\n",
                      step, yawAtStepStart, (float)imuYawDeg);
      }
      if (cancelled) break;
      vTaskDelay(pdMS_TO_TICKS(US_SCAN_SETTLE_MS));
    }
    
    // Leggi distanza (mediana per robustezza)
    float dist = usReadMedianCm(US_MEDIAN_SAMPLES);
    xSemaphoreTake(usMutex, portMAX_DELAY);
    cancelled = usState.scanCancelRequested;
    xSemaphoreGive(usMutex);
    if (cancelled) break;
    float actualAngle = imuYawDeg;
    
    // Salva nel buffer
    xSemaphoreTake(usMutex, portMAX_DELAY);
    usState.scanData[step] = dist;
    usState.scanAngles[step] = actualAngle;
    usState.scanPoints = step + 1;
    xSemaphoreGive(usMutex);
    
    // Invia punto al server in tempo reale (per aggiornamento live sulla dashboard)
    if (wsCmdConnected) {
      char payload[128];
      snprintf(payload, sizeof(payload),
        "{\"event\":\"scan_point\",\"step\":%d,\"angle\":%.1f,\"distance\":%.1f}",
        step, actualAngle, dist);
      enqueueCmdTelemetry(payload);
    }
    
    // Aggiorna progress sul display
    uint8_t pct = (uint8_t)((step + 1) * 100 / totalSteps);
    display.showProgress(pct, "Scansione...", 0);
    
    Serial.printf("[US-SCAN] Step %d/%d: angolo=%.1f° dist=%.1f cm\n",
                  step + 1, totalSteps, actualAngle, dist);
  }
  
  // Scansione completata — torna alla posizione iniziale (opzionale)
  // float returnDiff = startYaw - imuYawDeg;
  // while (returnDiff > 180.0f) returnDiff -= 360.0f;
  // while (returnDiff < -180.0f) returnDiff += 360.0f;
  
  // if (fabsf(returnDiff) > 5.0f) {
  //   if (returnDiff > 0) motorTurnRight(150);
  //   else motorTurnLeft(150);
    
  //   uint32_t retStart = millis();
  //   while (millis() - retStart < 3000) {
  //     float rem = startYaw - imuYawDeg;
  //     while (rem > 180.0f) rem -= 360.0f;
  //     while (rem < -180.0f) rem += 360.0f;
  //     if (fabsf(rem) < 3.0f) break;
  //     vTaskDelay(pdMS_TO_TICKS(10));
  //   }
  //   motorStop();
  // }


  
  // Marca come completata
  xSemaphoreTake(usMutex, portMAX_DELAY);
  cancelled = cancelled || usState.scanCancelRequested;
  usState.scanInProgress = false;
  usState.scanCancelRequested = false;
  usState.scanComplete = !cancelled;
  usScanStopReason = cancelled ? stopReason : "none";
  xSemaphoreGive(usMutex);

  if (cancelled) {
    motorStop();
    if (wsCmdConnected) {
      char payload[100];
      snprintf(payload, sizeof(payload), "{\"event\":\"scan_stopped\",\"reason\":\"%s\"}", stopReason);
      enqueueCmdMessage(payload);
    }
    display.showEyes();
    Serial.println("[US-SCAN] Scansione interrotta.");
    return;
  }


 // Ripristina follow-me se era attivo
  if (wasFollowing) {
      xSemaphoreTake(usMutex, portMAX_DELAY);
      usState.followActive = true;
      usState.mode = US_MODE_FOLLOW;
      xSemaphoreGive(usMutex);
  }


  
  // Invia dati completi al server
  if (wsCmdConnected) {
    // Invia come array JSON compatto
    char fullPayload[1400];
    const int headerLength = snprintf(fullPayload, sizeof(fullPayload),
      "{\"event\":\"scan_complete\",\"points\":%d,\"data\":[", totalSteps);

    bool payloadOk = headerLength > 0 &&
                     static_cast<size_t>(headerLength) < sizeof(fullPayload);
    size_t used = payloadOk ? static_cast<size_t>(headerLength) : 0;
    for (int i = 0; i < totalSteps; i++) {
      if (!appendScanPoint(fullPayload, sizeof(fullPayload), used,
                           usState.scanAngles[i], usState.scanData[i],
                           i == totalSteps - 1)) {
        payloadOk = false;
        break;
      }
    }
    if (payloadOk && used < sizeof(fullPayload)) {
      const int suffixLength = snprintf(fullPayload + used,
                                        sizeof(fullPayload) - used, "]}");
      payloadOk = suffixLength >= 0 &&
                  static_cast<size_t>(suffixLength) < sizeof(fullPayload) - used;
    } else {
      payloadOk = false;
    }

    if (payloadOk) {
      enqueueCmdMessage(fullPayload);
    } else {
      Serial.println("[US-SCAN] Payload scansione troppo grande, invio saltato.");
    }
  }
  
  // Torna agli occhi
  display.showEyes();
  Serial.println("[US-SCAN] Scansione completata!");
}


// ─── TASK: ULTRASUONI ────────────────────────────────────────────────────────
/*
 * Task dedicato per HC-SR04.
 * Gestisce:
 *   - Lettura periodica distanza (20Hz)
 *   - Anticollisione (sempre attiva in MONITOR mode)
 *   - Follow-me (quando attivato)
 *   - Scansione 360° (su richiesta)
 *
 * Priorità 5: alta come il microfono (sicurezza!)
 */
void taskUltrasonic(void* param) {
  Serial.println("[US Task] Avviato.");
  
  uint32_t lastReadMs = 0;
  uint32_t lastReportMs = 0;
  
  // Buffer per media mobile (filtro rumore)
  float distHistory[5] = {0};
  uint8_t histIdx = 0;
  uint8_t validReadings = 0;
  
  for (;;) {
    uint32_t now = millis();
    
    exploreTick(0, false);
    // ── Controlla se è richiesta una scansione ───────────────────────────
    bool doScan = false;
    xSemaphoreTake(usMutex, portMAX_DELAY);
    if (usState.scanRequested) {
      usState.scanRequested = false;
      usState.scanInProgress = true;
      doScan = true;
    }
    xSemaphoreGive(usMutex);
    
    if (doScan) {
      usScan360();
      memset(distHistory, 0, sizeof(distHistory));
      validReadings = 0;
      histIdx = 0;
      continue;  // Dopo la scansione, riprendi il loop normale
    }
    
    // ── Lettura periodica ────────────────────────────────────────────────
    if (now - lastReadMs >= US_READ_INTERVAL_MS) {
      lastReadMs = now;
      
      float rawDist = usReadDistanceCm();
      diagLastUsSampleMs = now;
      
      // Filtraggio: media mobile sulle letture valide
      float filteredDist = rawDist;
      if (rawDist > 0) {
        distHistory[histIdx] = rawDist;
        histIdx = (histIdx + 1) % 5;
        if (validReadings < 5) validReadings++;
        
        // Calcola media (escludendo valori non validi)
        float sum = 0;
        uint8_t cnt = 0;
        for (uint8_t i = 0; i < validReadings; i++) {
          if (distHistory[i] > 0) {
            sum += distHistory[i];
            cnt++;
          }
        }
        filteredDist = (cnt > 0) ? (sum / cnt) : rawDist;
      }
      
      // Aggiorna stato condiviso
      xSemaphoreTake(usMutex, portMAX_DELAY);
      usState.distanceCm = rawDist;
      usState.filteredDistanceCm = filteredDist;
      UltrasonicMode currentMode = usState.mode;
      xSemaphoreGive(usMutex);
      
      exploreTick(rawDist, true);
      // ── Logica in base alla modalità ───────────────────────────────────
      switch (currentMode) {
        case US_MODE_MONITOR:
          // Anticollisione sempre attiva
          usAnticollisionCheck(filteredDist);
          break;
          
        case US_MODE_FOLLOW:
          // Follow-me (include anticollisione implicita)
          usFollowMeLogic(filteredDist);
          break;
          
        case US_MODE_SCAN:
          // La scansione è gestita sopra con scanRequested
          break;
      }
    }
    
    // ── Report periodico al server (ogni 500ms) ─────────────────────────
    if (now - lastReportMs >= 500) {
      lastReportMs = now;
      
      if (wsCmdConnected) {
        xSemaphoreTake(usMutex, portMAX_DELAY);
        float dist = usState.filteredDistanceCm;
        float rawDist = usState.distanceCm;
        bool obstacle = usState.obstacleDetected;
        UltrasonicMode mode = usState.mode;
        bool scanning = usState.scanInProgress;
        xSemaphoreGive(usMutex);
        
        const char* followStatus = "inactive";
        if (mode == US_MODE_FOLLOW) {
          if (dist < 0 || dist > US_FOLLOW_MAX_CM) followStatus = "target_lost";
          else if (dist > US_FOLLOW_TARGET_CM + US_FOLLOW_TOLERANCE) {
            if (obstacle || dist <= US_ANTICOLLISION_CM) followStatus = "forward_blocked";
            else followStatus = motorsRunning && motorDirection == MOT_DIR_FORWARD ? "forward" : "forward_not_running";
          } else if (dist < US_FOLLOW_TARGET_CM - US_FOLLOW_TOLERANCE) followStatus = "reverse";
          else followStatus = "at_target";
        }
        uint32_t pwm[4] = {
          motorPwmAttached[0] ? ledcRead(MOT_L_IN1) : 0,
          motorPwmAttached[1] ? ledcRead(MOT_L_IN2) : 0,
          motorPwmAttached[2] ? ledcRead(MOT_R_IN1) : 0,
          motorPwmAttached[3] ? ledcRead(MOT_R_IN2) : 0
        };
        char payload[480];
        snprintf(payload, sizeof(payload),
          "{\"event\":\"us_data\","
          "\"distance_cm\":%.1f,\"raw_cm\":%.1f,"
          "\"obstacle\":%s,\"mode\":\"%s\",\"scanning\":%s,"
          "\"follow_status\":\"%s\",\"motors_running\":%s,\"last_watchdog_stop\":\"%s\","
          "\"pwm_attached\":[%s,%s,%s,%s],\"pwm_duty\":[%lu,%lu,%lu,%lu],\"motor_command\":[%d,%d]}",
          dist, rawDist,
          obstacle ? "true" : "false",
          mode == US_MODE_MONITOR ? "monitor" : 
            (mode == US_MODE_FOLLOW ? "follow" : "scan"),
          scanning ? "true" : "false", followStatus,
          motorsRunning ? "true" : "false", lastWatchdogStop,
          motorPwmAttached[0] ? "true" : "false", motorPwmAttached[1] ? "true" : "false",
          motorPwmAttached[2] ? "true" : "false", motorPwmAttached[3] ? "true" : "false",
          (unsigned long)pwm[0], (unsigned long)pwm[1], (unsigned long)pwm[2], (unsigned long)pwm[3],
          (int)motorSpeedLeft, (int)motorSpeedRight);
        
        enqueueCmdTelemetry(payload);
      }
    }
    
    vTaskDelay(pdMS_TO_TICKS(10));
  }
}




// ─── WEBSOCKET SETUP ─────────────────────────────────────────────────────────
void setupWebSockets() {
  wsAudio.begin(SERVER_HOST, SERVER_PORT, WS_AUDIO_PATH);
  wsAudio.onEvent(wsAudioEvent);
  wsAudio.setReconnectInterval(3000);

  wsCmd.begin(SERVER_HOST, SERVER_PORT, WS_CMD_PATH);
  wsCmd.onEvent(wsCmdEvent);
  wsCmd.setReconnectInterval(3000);

  Serial.println("[WS] WebSocket configurati.");
}

void notifyRobotStartupIfReady() {
  if (robotStartupEventSent || !wsAudioConnected || !wsCmdConnected) return;
  robotStartupEventSent = true;
  enqueueCmdMessage("{\"event\":\"robot_startup\"}");
  Serial.println("[WS] Evento di avvio inviato al server.");
}

// ─── WEBSOCKET EVENTS ────────────────────────────────────────────────────────
void wsAudioEvent(WStype_t type, uint8_t* payload, size_t length) {
  switch (type) {
    case WStype_CONNECTED:
      wsAudioConnected = true;
      Serial.println("[WS Audio] Connesso.");
      if (wsCmdConnected) display.setStartupPhase(STARTUP_READY);
      notifyRobotStartupIfReady();
      break;
    case WStype_DISCONNECTED:
      wsAudioConnected = false;
      Serial.println("[WS Audio] Disconnesso.");
      display.setStartupPhase(STARTUP_SERVER);
      break;
    default: break;
  }
}

void wsCmdEvent(WStype_t type, uint8_t* payload, size_t length) {
  switch (type) {
    case WStype_CONNECTED:
      wsCmdConnected = true;
      Serial.println("[WS Cmd] Connesso.");
      if (wsAudioConnected) display.setStartupPhase(STARTUP_READY);
      enqueueCmdMessage("{\"type\":\"hello\",\"device\":\"robot-esp32s3\",\"version\":\"1.0\"}");
      notifyRobotStartupIfReady();
      break;

    case WStype_DISCONNECTED:
      wsCmdConnected = false;
      Serial.println("[WS Cmd] Disconnesso.");
      display.setStartupPhase(STARTUP_SERVER);
      break;

    case WStype_TEXT: {
      //handleCommand((const char*)payload);
      if (cmdQueue != NULL && length < CMD_MAX_LEN) {
        CmdMsg msg;
        memcpy(msg.json, payload, length);
        msg.json[length] = '\0';  // null-terminate
        if (xQueueSend(cmdQueue, &msg, 0) != pdTRUE) {
          Serial.println("[WS Cmd] WARN: coda comandi piena, comando droppato!");
        }
      } else if (length >= CMD_MAX_LEN) {
        Serial.printf("[WS Cmd] WARN: comando troppo lungo (%d bytes)\n", length);
      }
      break;
    }
  

    case WStype_BIN: {
      //Chunk audio TTS — salva con lunghezza reale
      if (ttsQueue != NULL && length > 0) {
        TtsChunk chunk;
        // Alloca buffer della dimensione ESATTA ricevuta
        chunk.data = (uint8_t*)malloc(length);
        chunk.length = length;
        if (chunk.data) {
          memcpy(chunk.data, payload, length);
          if (xQueueSend(ttsQueue, &chunk, 0) != pdTRUE) {
            // Coda piena, libera memoria
            free(chunk.data);
            Serial.println("[TTS] Coda piena, chunk droppato.");
          }
        }
        ttsPlaying = true;
      }
      break;
    }

    default: break;
  }
}

// ─── FLUSH CODA TTS ──────────────────────────────────────────────────────────
// Svuota la coda TTS liberando tutta la memoria allocata
void flushTtsQueue() {
  TtsChunk chunk;
  while (xQueueReceive(ttsQueue, &chunk, 0) == pdTRUE) {
    if (chunk.data) {
      free(chunk.data);
    }
  }
  ttsPlaying = false;
  ttsEndReceived = false;
  if (speechPlaybackActive) {
    micEnableAfterMs = millis() + POST_TTS_COOLDOWN_MS;
    speechPlaybackActive = false;
  }
  Serial.println("[TTS] Coda svuotata.");
}


// ─── PARSER ESPRESSIONE DA STRINGA ───────────────────────────────────────────
EyeExpression parseExpression(const char* str) {
  if (!str) return EXP_NEUTRAL;
  
  if (strcmp(str, "neutral") == 0)       return EXP_NEUTRAL;
  if (strcmp(str, "happy") == 0)         return EXP_HAPPY;
  if (strcmp(str, "sad") == 0)           return EXP_SAD;
  if (strcmp(str, "angry") == 0)         return EXP_ANGRY;
  if (strcmp(str, "surprised") == 0)     return EXP_SURPRISED;
  if (strcmp(str, "sleepy") == 0)        return EXP_SLEEPY;
  if (strcmp(str, "thinking") == 0)      return EXP_THINKING;
  if (strcmp(str, "love") == 0)          return EXP_LOVE;
  if (strcmp(str, "wink") == 0)          return EXP_WINK;
  if (strcmp(str, "skeptical") == 0)     return EXP_SKEPTICAL;
  if (strcmp(str, "excited") == 0)       return EXP_EXCITED;
  if (strcmp(str, "confused") == 0)      return EXP_CONFUSED;
  
  Serial.printf("[DISP] Espressione sconosciuta: %s\n", str);
  return EXP_NEUTRAL;
}




// ─── GESTIONE COMANDI JSON ────────────────────────────────────────────────────
/*
 * Formato comando atteso dal server:
 * {
 *   "cmd": "set_led",
 *   "params": { "r": 255, "g": 0, "b": 0 }
 * }
 */
void handleCommand(const char* json) {
  Serial.printf("[CMD] Ricevuto: %s\n", json);

  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, json);
  if (err) {
    Serial.printf("[CMD] JSON error: %s\n", err.c_str());
    return;
  }

  const char* cmd = doc["cmd"];
  if (!cmd) return;
  if (strcmp(cmd, "run_diagnostics") == 0) { runDiagnostics(); return; }

  // ══════════════════════════════════════════════════════════════════════════
  // LED
  // ══════════════════════════════════════════════════════════════════════════

  // ── set_led ──────────────────────────────────────────────────────────────
  if (strcmp(cmd, "set_led") == 0) {
    uint8_t r = doc["params"]["r"].as<uint8_t>();
    uint8_t g = doc["params"]["g"].as<uint8_t>();
    uint8_t b = doc["params"]["b"].as<uint8_t>();

    // Comportamento : indirizzo i singoli led
    if (doc["params"].containsKey("led")) {
        int ledIdx = doc["params"]["led"].as<int>();
        if (ledIdx >= 0 && ledIdx < NEOPIXEL_COUNT) {
            strip.setPixelColor(ledIdx, strip.Color(r, g, b));
            strip.show();
        }
    } else {
        // Comportamento : tutti i LED uguali
        setLedColor(r, g, b);
    }


   
    ledEffect = LED_FX_NONE;
    armLedOverride(ledDurationParam(doc["params"]));

    // ACK con info LED
    char ack[100];
    if (doc["params"].containsKey("led")) {
        int ledIdx = doc["params"]["led"].as<int>();
        snprintf(ack, sizeof(ack),
            "{\"ack\":\"set_led\",\"led\":%d,\"r\":%d,\"g\":%d,\"b\":%d}",
            ledIdx, r, g, b);
    } else {
        snprintf(ack, sizeof(ack),
            "{\"ack\":\"set_led\",\"r\":%d,\"g\":%d,\"b\":%d}", r, g, b);
    }
    enqueueCmdMessage(ack);
  }

  // ── set_led_off ───────────────────────────────────────────────────────────
  else if (strcmp(cmd, "set_led_off") == 0) {
    ledEffect = LED_FX_NONE;
    strip.clear();
    strip.show();
    armLedOverride(ledDurationParam(doc["params"]));
    enqueueCmdMessage("{\"ack\":\"set_led_off\"}");
  }
  else if (strcmp(cmd, "set_led_auto") == 0) {
    ledEffect = LED_FX_NONE;
    userLedPermanent = false;
    userLedOverride = false;
    enqueueCmdMessage("{\"ack\":\"set_led_auto\"}");
  }
  else if (strcmp(cmd, "set_led_rainbow") == 0) {
    ledFxSpeed = constrain((int)(doc["params"]["speed"] | 5), 1, 10);
    ledEffect = LED_FX_RAINBOW;
    armLedOverride(ledDurationParam(doc["params"]));
    enqueueCmdMessage("{\"ack\":\"set_led_rainbow\"}");
  }
  else if (strcmp(cmd, "set_led_zone") == 0) {
    const char* zone = doc["params"]["zone"] | "all";
    const uint8_t r = doc["params"]["r"] | 0;
    const uint8_t g = doc["params"]["g"] | 0;
    const uint8_t b = doc["params"]["b"] | 0;
    uint8_t start = 0, count = NEOPIXEL_COUNT;
    if      (strcmp(zone, "existing") == 0) { start = NEOPIXEL_EXISTING_START;    count = NEOPIXEL_EXISTING_COUNT; }
    else if (strcmp(zone, "left") == 0)     { start = NEOPIXEL_FRONT_LEFT_START;  count = NEOPIXEL_FRONT_COUNT; }
    else if (strcmp(zone, "right") == 0)    { start = NEOPIXEL_FRONT_RIGHT_START; count = NEOPIXEL_FRONT_COUNT; }
    else if (strcmp(zone, "front") == 0)    { start = NEOPIXEL_FRONT_LEFT_START;  count = NEOPIXEL_FRONT_COUNT * 2; }
    else if (strcmp(zone, "custom") == 0)   { start = doc["params"]["start"] | 0; count = doc["params"]["count"] | 1; }
    ledEffect = LED_FX_NONE;
    setLedZoneColor(start, count, r, g, b);
    armLedOverride(ledDurationParam(doc["params"]));
    char ack[96];
    snprintf(ack, sizeof(ack), "{\"ack\":\"set_led_zone\",\"zone\":\"%s\",\"start\":%d,\"count\":%d}", zone, start, count);
    enqueueCmdMessage(ack);
  }
  else if (strcmp(cmd, "set_led_frame") == 0) {
    const char* hex = doc["params"]["hex"] | "";
    const size_t n = min((size_t)NEOPIXEL_COUNT, (size_t)(strlen(hex) / 6));
    char buf[7] = {0};
    for (size_t i = 0; i < n; i++) {
      memcpy(buf, hex + i * 6, 6);
      const uint32_t c = strtoul(buf, nullptr, 16);
      strip.setPixelColor(i, strip.Color((c >> 16) & 0xFF, (c >> 8) & 0xFF, c & 0xFF));
    }
    ledEffect = LED_FX_NONE;
    strip.show();
    armLedOverride(ledDurationParam(doc["params"]));
    if (!(doc["params"]["quiet"] | false)) enqueueCmdMessage("{\"ack\":\"set_led_frame\"}");
  }
  else if (strcmp(cmd, "set_led_brightness") == 0) {
    int br = constrain((int)(doc["params"]["brightness"] | 40), 5, 255);
    strip.setBrightness(br);
    strip.show();
    char ack[64];
    snprintf(ack, sizeof(ack), "{\"ack\":\"set_led_brightness\",\"brightness\":%d}", br);
    enqueueCmdMessage(ack);
  }
  else if (strcmp(cmd, "set_led_effect") == 0) {
    const LedEffect e = parseLedEffect(doc["params"]["effect"] | "none");
    if (e == LED_FX_NONE) {
      ledEffect = LED_FX_NONE;
      userLedPermanent = false;
      userLedOverride = false;
    } else {
      ledFxR = doc["params"]["r"] | 0;
      ledFxG = doc["params"]["g"] | 120;
      ledFxB = doc["params"]["b"] | 255;
      ledFxSpeed = constrain((int)(doc["params"]["speed"] | 5), 1, 10);
      ledEffect = e;
      armLedOverride(ledDurationParam(doc["params"]));
    }
    char ack[80];
    snprintf(ack, sizeof(ack), "{\"ack\":\"set_led_effect\",\"effect\":\"%s\"}", ledEffectName(e));
    enqueueCmdMessage(ack);
  }
  else if (strcmp(cmd, "set_led_pattern") == 0) {
    ledEffect = LED_FX_NONE;   // ferma il render mentre scriviamo
    const bool append = doc["params"]["append"] | false;

    JsonArrayConst pal = doc["params"]["palette"];
    if (!pal.isNull()) {
      ledPaletteCount = 0;
      for (JsonVariantConst c : pal) {
        if (ledPaletteCount >= LED_PALETTE_MAX) break;
        ledPalette[ledPaletteCount++] = strtoul(c | "000000", nullptr, 16);
      }
    }
    if (!append) ledPatternCount = 0;
    for (JsonVariantConst fr : doc["params"]["frames"].as<JsonArrayConst>()) {
      if (ledPatternCount >= LED_PATTERN_MAX_FRAMES) break;
      const char* s = fr | "";
      const size_t len = strlen(s);
      for (uint16_t i = 0; i < NEOPIXEL_COUNT; i++) {
        const char ch = i < len ? s[i] : '0';
        ledPatternFrames[ledPatternCount][i] = (ch >= '0' && ch <= '9') ? ch - '0' : 255;
      }
      ledPatternCount++;
    }
    ledPatternFrameMs = constrain((int)(doc["params"]["frame_ms"] | 150), 30, 5000);
    ledPatternLoop = doc["params"]["loop"] | true;

    if (ledPatternCount > 0 && ledPaletteCount > 0) {
      ledPatternStartMs = millis();
      ledEffect = LED_FX_PATTERN;
      armLedOverride(ledDurationParam(doc["params"]));
    }
    char ack[96];
    snprintf(ack, sizeof(ack), "{\"ack\":\"set_led_pattern\",\"frames\":%d,\"colors\":%d}", ledPatternCount, ledPaletteCount);
    enqueueCmdMessage(ack);
  }

  // ══════════════════════════════════════════════════════════════════════════
  // DISPLAY
  // ══════════════════════════════════════════════════════════════════════════

  // ── display_expression ────────────────────────────────────────────────────
  // {"cmd":"display_expression","params":{"expression":"happy"}}
  else if (strcmp(cmd, "display_expression") == 0) {
    const char* expStr = doc["params"]["expression"].as<const char*>();
    if (expStr) {
      EyeExpression exp = parseExpression(expStr);
      display.setExpression(exp);
      display.showEyes();  // assicura modalità occhi
      
      char ack[80];
      snprintf(ack, sizeof(ack),
        "{\"ack\":\"display_expression\",\"expression\":\"%s\"}", expStr);
      enqueueCmdMessage(ack);
    }
  }

  // ── display_look ──────────────────────────────────────────────────────────
  // {"cmd":"display_look","params":{"direction":"left"}}
  else if (strcmp(cmd, "display_look") == 0) {
    const char* dirStr = doc["params"]["direction"].as<const char*>();
    if (dirStr) {
      LookDirection dir = LOOK_CENTER;
      if (strcmp(dirStr, "left") == 0)       dir = LOOK_LEFT;
      else if (strcmp(dirStr, "right") == 0) dir = LOOK_RIGHT;
      else if (strcmp(dirStr, "up") == 0)    dir = LOOK_UP;
      else if (strcmp(dirStr, "down") == 0)  dir = LOOK_DOWN;
      
      display.setLookDirection(dir);
      enqueueCmdMessage("{\"ack\":\"display_look\"}");
    }
  }

  // ── display_text ──────────────────────────────────────────────────────────
  // {"cmd":"display_text","params":{"line1":"Ciao!","line2":"Come stai?","size":2,"duration_ms":5000}}
  else if (strcmp(cmd, "display_text") == 0) {
    const char* l1 = doc["params"]["line1"] | "";
    const char* l2 = doc["params"]["line2"] | "";
    const char* l3 = doc["params"]["line3"] | "";
    const char* l4 = doc["params"]["line4"] | "";
    uint8_t size = doc["params"]["size"] | 1;
    uint32_t dur = doc["params"]["duration_ms"] | 5000;
    
    display.showText(l1, l2, l3, l4, size, dur);
    enqueueCmdMessage("{\"ack\":\"display_text\"}");
  }

  // ── display_progress ──────────────────────────────────────────────────────
  // {"cmd":"display_progress","params":{"percent":75,"label":"Caricamento...","duration_ms":0}}
  else if (strcmp(cmd, "display_progress") == 0) {
    uint8_t pct = doc["params"]["percent"] | 0;
    const char* label = doc["params"]["label"] | "";
    uint32_t dur = doc["params"]["duration_ms"] | 0;
    
    display.showProgress(pct, label, dur);
    enqueueCmdMessage("{\"ack\":\"display_progress\"}");
  }

  // ── display_icon ──────────────────────────────────────────────────────────
  // {"cmd":"display_icon","params":{"icon_id":4,"text":"Fatto!","duration_ms":3000}}
  else if (strcmp(cmd, "display_icon") == 0) {
    uint8_t iconId = doc["params"]["icon_id"] | 0;
    const char* text = doc["params"]["text"] | "";
    uint32_t dur = doc["params"]["duration_ms"] | 3000;
    
    xSemaphoreTake(display.mutex, portMAX_DELAY);
    display.state.mode = DMODE_ICON;
    display.state.iconId = iconId;
    strncpy(display.state.iconText, text, sizeof(display.state.iconText) - 1);
    display.state.customModeUntilMs = (dur > 0) ? millis() + dur : 0;
    xSemaphoreGive(display.mutex);
    
    enqueueCmdMessage("{\"ack\":\"display_icon\"}");
  }

  // ── display_split ─────────────────────────────────────────────────────────
  // {"cmd":"display_split","params":{"line1":"T: 24°C","line2":"Wifi: OK","line3":"Batt: 85%","duration_ms":10000}}
  else if (strcmp(cmd, "display_split") == 0) {
    const char* l1 = doc["params"]["line1"] | "";
    const char* l2 = doc["params"]["line2"] | "";
    const char* l3 = doc["params"]["line3"] | "";
    uint32_t dur = doc["params"]["duration_ms"] | 10000;
    
    xSemaphoreTake(display.mutex, portMAX_DELAY);
    display.state.mode = DMODE_SPLIT;
    strncpy(display.state.textLine1, l1, sizeof(display.state.textLine1) - 1);
    strncpy(display.state.textLine2, l2, sizeof(display.state.textLine2) - 1);
    strncpy(display.state.textLine3, l3, sizeof(display.state.textLine3) - 1);
    display.state.customModeUntilMs = (dur > 0) ? millis() + dur : 0;
    xSemaphoreGive(display.mutex);
    
    enqueueCmdMessage("{\"ack\":\"display_split\"}");
  }

  // ── display_eyes ──────────────────────────────────────────────────────────
  // {"cmd":"display_eyes"} — forza ritorno a modalità occhi
  else if (strcmp(cmd, "display_eyes") == 0) {
    display.showEyes();
    enqueueCmdMessage("{\"ack\":\"display_eyes\"}");
  }




  // ══════════════════════════════════════════════════════════════════════════
  // MOTORI
  // ══════════════════════════════════════════════════════════════════════════

  else if (strcmp(cmd, "explore_control") == 0) {
    const char* action = doc["params"]["action"] | "";
    exploreCommand(action);
    enqueueCmdMessage("{\"ack\":\"explore_control\"}");
    return;
  }
  else if ((strcmp(cmd, "move_forward") == 0 || strcmp(cmd, "move_backward") == 0 ||
       strcmp(cmd, "turn_left") == 0 || strcmp(cmd, "turn_right") == 0) &&
      (exploreOwnsMotion() || usState.scanRequested || usState.scanInProgress)) {
    enqueueCmdMessage("{\"event\":\"move_blocked\",\"reason\":\"motion_busy\"}");
    return;
  }

  // ── move_forward ──────────────────────────────────────────────────────────
  else if (strcmp(cmd, "move_forward") == 0) {
    uint8_t speed = doc["params"]["speed"].as<uint8_t>();
    uint32_t duration = doc["params"]["duration_ms"].as<uint32_t>();
    if (speed == 0) speed = 150;  // default
    motorForward(speed);
    motorStopTime = (duration > 0) ? millis() + duration : 0;
    char ack[80];
    snprintf(ack, sizeof(ack),
      "{\"ack\":\"move_forward\",\"speed\":%d,\"duration_ms\":%lu}", speed, duration);
    enqueueCmdMessage(ack);
  }

  // ── move_backward ─────────────────────────────────────────────────────────
  else if (strcmp(cmd, "move_backward") == 0) {
    uint8_t speed = doc["params"]["speed"].as<uint8_t>();
    uint32_t duration = doc["params"]["duration_ms"].as<uint32_t>();
    if (speed == 0) speed = 150;
    motorBackward(speed);
    motorStopTime = (duration > 0) ? millis() + duration : 0;
    char ack[80];
    snprintf(ack, sizeof(ack),
      "{\"ack\":\"move_backward\",\"speed\":%d,\"duration_ms\":%lu}", speed, duration);
    enqueueCmdMessage(ack);
  }

  // ── turn_left ─────────────────────────────────────────────────────────────
  else if (strcmp(cmd, "turn_left") == 0) {
    uint8_t speed = doc["params"]["speed"].as<uint8_t>();
    uint32_t duration = doc["params"]["duration_ms"].as<uint32_t>();
    if (speed == 0) speed = 150;
    motorTurnLeft(speed);
    motorStopTime = (duration > 0) ? millis() + duration : 0;
    char ack[80];
    snprintf(ack, sizeof(ack),
      "{\"ack\":\"turn_left\",\"speed\":%d,\"duration_ms\":%lu}", speed, duration);
    enqueueCmdMessage(ack);
  }

  // ── turn_right ────────────────────────────────────────────────────────────
  else if (strcmp(cmd, "turn_right") == 0) {
    uint8_t speed = doc["params"]["speed"].as<uint8_t>();
    uint32_t duration = doc["params"]["duration_ms"].as<uint32_t>();
    if (speed == 0) speed = 150;
    motorTurnRight(speed);
    motorStopTime = (duration > 0) ? millis() + duration : 0;
    char ack[80];
    snprintf(ack, sizeof(ack),
      "{\"ack\":\"turn_right\",\"speed\":%d,\"duration_ms\":%lu}", speed, duration);
    enqueueCmdMessage(ack);
  }

  // ── stop ──────────────────────────────────────────────────────────────────
  else if (strcmp(cmd, "stop") == 0) {
    exploreCommand("stop");
    cancelUsScan();
    motorStop();
    enqueueCmdMessage("{\"ack\":\"stop\"}");
  }

  // ══════════════════════════════════════════════════════════════════════════
  // SISTEMA
  // ══════════════════════════════════════════════════════════════════════════

  // ── state_update ──────────────────────────────────────────────────────────
  else if (strcmp(cmd, "state_update") == 0) {
    const char* state = doc["params"]["state"].as<const char*>();
    if (state) {
      if (strcmp(state, "processing") == 0) {
        setState(PROCESSING);
        flushTtsQueue();
      }
      else if (strcmp(state, "idle") == 0) {
        // Il server può terminare l'invio prima che lo speaker abbia finito.
        if (!speechPlaybackActive) setState(IDLE);
      }
    }
  }

  // ── tts_start ─────────────────────────────────────────────────────────────
  else if (strcmp(cmd, "tts_start") == 0) {
    ttsEndReceived = false;
    ttsPlaying = true;
    speechPlaybackActive = true;
    setState(SPEAKING);
    if (!userLedPermanent && ledEffect == LED_FX_NONE) userLedOverride = false;

     // Imposta espressione dal server
    const char* expStr = doc["params"]["expression"] | (const char*)nullptr;
    if (expStr) {
        serverExpression = parseExpression(expStr);
        serverExpressionActive = true;
        display.setExpression(serverExpression);
    } else {
        serverExpression = EXP_HAPPY;
        serverExpressionActive = true;
        display.setExpression(EXP_HAPPY);
    }

    // NON chiamare showEyes() se c'è un display custom attivo con timeout
    xSemaphoreTake(display.mutex, portMAX_DELAY);
    bool hasCustomContent = (display.state.mode != DMODE_EYES) && 
                            (display.state.customModeUntilMs > millis());
    xSemaphoreGive(display.mutex);
    
    if (!hasCustomContent) {
        display.showEyes();
    }
    // Se c'è contenuto custom, gli occhi torneranno automaticamente
    // quando customModeUntilMs scade, e useranno serverExpression



  }

  // ── tts_end ───────────────────────────────────────────────────────────────
  else if (strcmp(cmd, "tts_end") == 0) {
    ttsEndReceived = true;
  }


    // ── music_start ───────────────────────────────────────────────────────────
  else if (strcmp(cmd, "music_start") == 0) {
    ttsEndReceived = false;
    ttsPlaying = true;
    setState(PLAYING_MUSIC);
    if (!userLedPermanent && ledEffect == LED_FX_NONE) userLedOverride = false;

    const char* title = doc["params"]["title"] | "Musica";
    display.showMusic(title);
  }

  // ── music_stop ────────────────────────────────────────────────────────────
  else if (strcmp(cmd, "music_stop") == 0) {
    ttsEndReceived = true; // Sfruttiamo la stessa logica di fine del TTS
    display.showEyes();    // Torna agli occhi
  }

  // ── ping ──────────────────────────────────────────────────────────────────
  else if (strcmp(cmd, "ping") == 0) {
    enqueueCmdMessage("{\"ack\":\"pong\"}");
  }

    // ══════════════════════════════════════════════════════════════════════════
  // ULTRASUONI
  // ══════════════════════════════════════════════════════════════════════════

  // ── us_get_distance ───────────────────────────────────────────────────────
  // {"cmd":"us_get_distance"}
  else if (strcmp(cmd, "us_get_distance") == 0) {
    xSemaphoreTake(usMutex, portMAX_DELAY);
    float dist = usState.filteredDistanceCm;
    float raw = usState.distanceCm;
    bool obstacle = usState.obstacleDetected;
    xSemaphoreGive(usMutex);
    
    char ack[128];
    snprintf(ack, sizeof(ack),
      "{\"ack\":\"us_get_distance\",\"distance_cm\":%.1f,\"raw_cm\":%.1f,\"obstacle\":%s}",
      dist, raw, obstacle ? "true" : "false");
    enqueueCmdMessage(ack);
  }

  // ── us_set_mode ───────────────────────────────────────────────────────────
  // {"cmd":"us_set_mode","params":{"mode":"monitor|follow|scan"}}
  else if (strcmp(cmd, "us_set_mode") == 0) {
    if (exploreOwnsMotion()) {
      enqueueCmdMessage("{\"ack\":\"us_set_mode\",\"status\":\"busy\"}");
      return;
    }
    const char* modeStr = doc["params"]["mode"].as<const char*>();
    if (modeStr) {
      if (strcmp(modeStr, "scan") == 0) {
        bool accepted = requestUsScan();
        enqueueCmdMessage(accepted ? "{\"ack\":\"us_set_mode\",\"mode\":\"scan\"}"
                                   : "{\"ack\":\"us_set_mode\",\"status\":\"busy\"}");
        return;
      }
      xSemaphoreTake(usMutex, portMAX_DELAY);
      if (strcmp(modeStr, "monitor") == 0) {
        usState.mode = US_MODE_MONITOR;
        usState.followActive = false;
      } else if (strcmp(modeStr, "follow") == 0) {
        lastWatchdogStop = "none";
        usState.mode = US_MODE_FOLLOW;
        usState.followActive = true;
        int requestedSpeed = doc["params"]["speed"] | US_FOLLOW_PWM_DEFAULT;
        usState.followSpeed = constrain(requestedSpeed, US_FOLLOW_PWM_MIN, 255);
      }
      xSemaphoreGive(usMutex);
      
      char ack[80];
      snprintf(ack, sizeof(ack), "{\"ack\":\"us_set_mode\",\"mode\":\"%s\"}", modeStr);
      enqueueCmdMessage(ack);
    }
  }

  // ── us_set_thresholds ─────────────────────────────────────────────────────
  // {"cmd":"us_set_thresholds","params":{"anticollision_cm":25,"slowdown_cm":50}}
  else if (strcmp(cmd, "us_set_thresholds") == 0) {
    // Per ora usiamo le costanti, ma potremmo renderle variabili
    // Questo comando è un placeholder per futura configurabilità
    enqueueCmdMessage("{\"ack\":\"us_set_thresholds\",\"note\":\"using compile-time defaults\"}");
  }

  // ── us_scan ───────────────────────────────────────────────────────────────
  // {"cmd":"us_scan"} — shortcut per avviare scansione
  else if (strcmp(cmd, "us_scan") == 0) {
    bool accepted = !exploreOwnsMotion() && requestUsScan();
    enqueueCmdMessage(accepted ? "{\"ack\":\"us_scan\",\"status\":\"started\"}"
                               : "{\"ack\":\"us_scan\",\"status\":\"busy\"}");
  }

  else if (strcmp(cmd, "us_stop_scan") == 0) {
    bool active = cancelUsScan();
    enqueueCmdMessage(active ? "{\"ack\":\"us_stop_scan\",\"status\":\"stopping\"}"
                             : "{\"ack\":\"us_stop_scan\",\"status\":\"idle\"}");
  }

  // ── us_follow_config ──────────────────────────────────────────────────────
  // {"cmd":"us_follow_config","params":{"target_cm":100,"speed":130}}
  else if (strcmp(cmd, "us_follow_config") == 0) {
    // Nota: per renderli dinamici, dovremmo usare variabili invece di #define
    // Per ora logghiamo e usiamo i default
    int requestedSpeed = doc["params"]["speed"] | US_FOLLOW_PWM_DEFAULT;
    uint8_t speed = constrain(requestedSpeed, US_FOLLOW_PWM_MIN, 255);
    xSemaphoreTake(usMutex, portMAX_DELAY);
    usState.followSpeed = speed;
    xSemaphoreGive(usMutex);
    
    char ack[80];
    snprintf(ack, sizeof(ack), "{\"ack\":\"us_follow_config\",\"speed\":%d}", speed);
    enqueueCmdMessage(ack);
  }

    // ── us_get_scan_data ──────────────────────────────────────────────────────
  // {"cmd":"us_get_scan_data"} — richiedi ultimi dati scansione
  else if (strcmp(cmd, "us_get_scan_data") == 0) {
    xSemaphoreTake(usMutex, portMAX_DELAY);
    bool hasData = usState.scanComplete;
    uint8_t points = usState.scanPoints;
    if (points > 36) points = 36;  // limite degli array scanAngles/scanData
    xSemaphoreGive(usMutex);
    
    if (!hasData || points == 0) {
      enqueueCmdMessage("{\"ack\":\"us_get_scan_data\",\"available\":false}");
    } else {
      // Invia i dati (stessa logica di scan_complete)
      char fullPayload[1400];
      const int headerLength = snprintf(fullPayload, sizeof(fullPayload),
        "{\"ack\":\"us_get_scan_data\",\"available\":true,\"points\":%d,\"data\":[", points);

      bool payloadOk = headerLength > 0 &&
                       static_cast<size_t>(headerLength) < sizeof(fullPayload);
      size_t used = payloadOk ? static_cast<size_t>(headerLength) : 0;

      xSemaphoreTake(usMutex, portMAX_DELAY);
      for (int i = 0; i < points; i++) {
        if (!appendScanPoint(fullPayload, sizeof(fullPayload), used,
                             usState.scanAngles[i], usState.scanData[i],
                             i == points - 1)) {
          payloadOk = false;
          break;
        }
      }
      xSemaphoreGive(usMutex);

      if (payloadOk && used < sizeof(fullPayload)) {
        const int suffixLength = snprintf(fullPayload + used,
                                          sizeof(fullPayload) - used, "]}");
        payloadOk = suffixLength >= 0 &&
                    static_cast<size_t>(suffixLength) < sizeof(fullPayload) - used;
      } else {
        payloadOk = false;
      }

      if (payloadOk) {
        enqueueCmdMessage(fullPayload);
      } else {
        enqueueCmdMessage("{\"ack\":\"us_get_scan_data\",\"available\":false,\"reason\":\"payload_too_large\"}");
      }
    }
  }

  // ── us_stop_follow ────────────────────────────────────────────────────────
  // {"cmd":"us_stop_follow"} — ferma follow-me e torna a monitor
  else if (strcmp(cmd, "us_stop_follow") == 0) {
    if (exploreOwnsMotion()) {
      enqueueCmdMessage("{\"ack\":\"us_stop_follow\",\"status\":\"busy\"}");
      return;
    }
    xSemaphoreTake(usMutex, portMAX_DELAY);
    usState.mode = US_MODE_MONITOR;
    usState.followActive = false;
    xSemaphoreGive(usMutex);
    motorStop();
    enqueueCmdMessage("{\"ack\":\"us_stop_follow\"}");
  }

  // ── us_calibrate_yaw ──────────────────────────────────────────────────────
  // {"cmd":"us_calibrate_yaw"} — resetta lo yaw a 0 (posizione corrente = nord)
  else if (strcmp(cmd, "us_calibrate_yaw") == 0) {
    if (exploreOwnsMotion() || usState.scanRequested || usState.scanInProgress) {
      enqueueCmdMessage("{\"ack\":\"us_calibrate_yaw\",\"status\":\"busy\"}");
      return;
    }
    imuYawDeg = 0.0f;
    enqueueCmdMessage("{\"ack\":\"us_calibrate_yaw\",\"yaw\":0}");
    Serial.println("[US] Yaw resettato a 0°.");
  }






  // ── sconosciuto ───────────────────────────────────────────────────────────
  else {
    Serial.printf("[CMD] Comando sconosciuto: %s\n", cmd);
  }
}


// ─── TASK: COMMAND PROCESSOR ─────────────────────────────────────────────────
/*
 * Processa i comandi dalla coda in un task dedicato.
 * Vantaggi:
 *   - Il callback WS ritorna SUBITO → la libreria può ricevere il prossimo msg
 *   - I comandi vengono processati in ordine FIFO
 *   - Se un comando è "lento" (es. invio ACK), non blocca la ricezione
 *   - Priorità 7 = alta, viene eseguito appena c'è un comando in coda
 */
void taskCommandProcessor(void* param) {
  Serial.println("[CMD Task] Avviato.");
  CmdMsg msg;

  for (;;) {
    // Blocca finché non arriva un comando (nessun polling, efficiente)
    if (xQueueReceive(cmdQueue, &msg, portMAX_DELAY) == pdTRUE) {
      handleCommand(msg.json);
    }
  }
}

// ─── TASK: DISPLAY ───────────────────────────────────────────────────────────
/*
 * Aggiorna il display a ~25fps.
 * Gestisce:
 *   - Animazioni occhi autonome (blink, sguardo)
 *   - Cambio espressione in base allo stato robot
 *   - Contenuti custom da LLM
 */
void taskDisplay(void* param) {
  Serial.println("[DISP Task] Avviato.");
  
  RobotState lastState = (RobotState)-1;
  
  for (;;) {
    RobotState s = getState();
    
    // ── Cambio espressione automatico ────────────────────────────────
    // Solo se il server NON ha impostato un'espressione specifica
    if (s != lastState && display.state.mode == DMODE_EYES) {
        if (!serverExpressionActive) {
            // Espressione automatica basata sullo stato
            switch (s) {
                case IDLE:       display.setExpression(EXP_NEUTRAL);   break;
                case LISTENING:  display.setExpression(EXP_SURPRISED); break;
                case PROCESSING: display.setExpression(EXP_THINKING);  break;
                case SPEAKING:   display.setExpression(EXP_HAPPY);     break;
            }
        } else if (s == SPEAKING) {
            // Usa l'espressione del server
            display.setExpression(serverExpression);
        }
        lastState = s;
    }

    // ── Animazione parlato: usa l'espressione LLM come BASE ─────────
    if (s == SPEAKING && display.state.mode == DMODE_EYES) {
        static uint32_t lastSpeakChange = 0;
        if (millis() - lastSpeakChange > 2500) {
            if (serverExpressionActive) {
                // ★ FIX: alterna tra espressione LLM e variazioni coerenti
                int r = random(100);
                if (r < 60) {
                    display.setExpression(serverExpression);  // torna all'originale
                } else if (r < 80) {
                    display.setExpression(EXP_WINK);  // variazione leggera
                } else {
                    display.setExpression(EXP_NEUTRAL);  // pausa neutra
                }
            } else {
                // Fallback: comportamento originale
                int r = random(100);
                if (r < 40) display.setExpression(EXP_HAPPY);
                else if (r < 60) display.setExpression(EXP_NEUTRAL);
                else if (r < 75) display.setExpression(EXP_EXCITED);
                else display.setExpression(EXP_WINK);
            }
            lastSpeakChange = millis();
        }
    }
    
    // ── Reset flag server quando torna IDLE ─────────────────────────
    if (s == IDLE && lastState != IDLE) {
        serverExpressionActive = false;
    }
    
    // ── Disconnessione: occhi tristi ────────────────────────────────────
    if (!wsAudioConnected || !wsCmdConnected) {
      display.setExpression(EXP_SAD);
    }
    
    // ── Update rendering (~25fps) ───────────────────────────────────────
    display.update();
    
    vTaskDelay(pdMS_TO_TICKS(40));  // 25fps
  }
}


// ─── TASK: MICROFONO + VAD ───────────────────────────────────────────────────
void taskMic(void* param) {
  static int32_t rawBuf[I2S_DMA_BUF_LEN];
  static int16_t pcmBuf[I2S_DMA_BUF_LEN];

  bool inSpeech      = false;
  uint32_t lastVoiceMs  = 0;
  uint32_t speechStartMs = 0;

  Serial.println("[MIC Task] Avviato.");

  for (;;) {
    // Non ascoltare se stiamo riproducendo TTS o elaborando
    RobotState currentState = getState();  // accesso thread-safe
    if (speechPlaybackActive || currentState == SPEAKING || currentState == PROCESSING) {
      // Se eravamo in ascolto, resetta
      if (inSpeech) {
        inSpeech = false;
        Serial.println("[VAD] Reset — stato cambiato durante ascolto.");
      }
      // Drena continuamente il buffer DMA per evitare accumulo
      // Questo è CRITICO: se non leggiamo, il buffer si riempie di audio TTS
      size_t bytesRead = 0;
      i2s_read(I2S_MIC_PORT, rawBuf, sizeof(rawBuf), &bytesRead, pdMS_TO_TICKS(20));
      // Scarta tutto — non processare

      vTaskDelay(pdMS_TO_TICKS(50));
      continue;
    }

    // Flush hardware del buffer I2S
    i2s_zero_dma_buffer(I2S_MIC_PORT);

    // *** COOLDOWN POST-TTS: non ascoltare finché non è passato il tempo ***
    if (millis() < micEnableAfterMs) {
      // Leggi e scarta i campioni per svuotare il buffer DMA del microfono
      size_t bytesRead = 0;
      //i2s_read(I2S_MIC_PORT, rawBuf, sizeof(rawBuf), &bytesRead, portMAX_DELAY);
      esp_err_t err = i2s_read(I2S_MIC_PORT, rawBuf, sizeof(rawBuf), &bytesRead, pdMS_TO_TICKS(10));
      // Non processare — stiamo solo drenando il buffer
      //vTaskDelay(pdMS_TO_TICKS(10));
      continue;
    }
  
    // Flush hardware del buffer I2S
    i2s_zero_dma_buffer(I2S_MIC_PORT);

    //Serial.println("[MIC] Drain completato, ascolto attivo.");

    // ═══════════════════════════════════════════════════════════════════════
    // ASCOLTO NORMALE con VAD
    // ═══════════════════════════════════════════════════════════════════════

    size_t bytesRead = 0;
    i2s_read(I2S_MIC_PORT, rawBuf, sizeof(rawBuf), &bytesRead, portMAX_DELAY);

    size_t samplesRead = bytesRead / sizeof(int32_t);
    if (samplesRead == 0) continue;

    // INMP441: dato utile nei 18 bit MSB → shift right 14
    for (size_t i = 0; i < samplesRead; i++) {
      pcmBuf[i] = (int16_t)(rawBuf[i] >> 14);
    }

    int16_t rms = computeRMS(pcmBuf, samplesRead);
    diagMicRms = rms;
    diagLastMicSampleMs = millis();

    if (rms > VAD_THRESHOLD) {
      lastVoiceMs = millis();
      if (!inSpeech) {
        inSpeech      = true;
        speechStartMs = millis();
        setState(LISTENING); 
        // Disattiva LED override quando si inizia ad ascoltare
        if (!userLedPermanent && ledEffect == LED_FX_NONE) userLedOverride = false;
        Serial.println("[VAD] Inizio parlato");
      }

      // Accoda il chunk audio invece di chiamare wsAudio.sendBIN()
      size_t audioLen = samplesRead * sizeof(int16_t);
      if (audioLen <= sizeof(((AudioOutChunk*)0)->data)) {
        AudioOutChunk aoc;
        memcpy(aoc.data, pcmBuf, audioLen);
        aoc.length = audioLen;
        if (xQueueSend(audioOutQueue, &aoc, 0) != pdTRUE) {
          // Coda piena, drop silenzioso (meglio che crashare)
        }
      }

    } else if (inSpeech) {
      uint32_t silenceMs = millis() - lastVoiceMs;

      // Continua a inviare anche nel silenzio per non troncare parole finali
      if ((millis() - speechStartMs) < 15000) {
        size_t audioLen = samplesRead * sizeof(int16_t);
        if (audioLen <= sizeof(((AudioOutChunk*)0)->data)) {
          AudioOutChunk aoc;
          memcpy(aoc.data, pcmBuf, audioLen);
          aoc.length = audioLen;
          xQueueSend(audioOutQueue, &aoc, 0);
        }
      }

      if (silenceMs > VAD_SILENCE_MS) {
        uint32_t speechDuration = lastVoiceMs - speechStartMs;
        if (speechDuration > VAD_MIN_SPEECH_MS) {
          Serial.printf("[VAD] Fine parlato (%lums)\n", speechDuration);

          // Accoda il messaggio end_of_speech via textOutQueue
          TextOutMsg tom;
          snprintf(tom.text, TEXT_OUT_MAX_LEN,
            "{\"type\":\"end_of_speech\"}");
          xQueueSend(textOutQueue, &tom, pdMS_TO_TICKS(100));

          setState(PROCESSING); 
        } else {
          Serial.println("[VAD] Troppo breve, ignorato.");
          setState(IDLE); 
        }
        inSpeech = false;
      }
    }

    vTaskDelay(pdMS_TO_TICKS(1));
  }
}

// ─── TASK: SPEAKER TTS ───────────────────────────────────────────────────────
void taskSpeaker(void* param) {
  Serial.println("[SPK Task] Avviato.");

  // Contatore per timeout sicurezza (evita blocco infinito in SPEAKING)
  uint32_t lastChunkMs = 0;
  const uint32_t TTS_TIMEOUT_MS = 5000;  // se nessun chunk per 5s, forza fine

  for (;;) {
    TtsChunk chunk;

    if (xQueueReceive(ttsQueue, &chunk, pdMS_TO_TICKS(100)) == pdTRUE) {
      // Chunk ricevuto — riproduci
      if (chunk.data && chunk.length > 0) {
        size_t written = 0;
        // Usa la lunghezza REALE del chunk, non una costante
        i2s_write(I2S_SPK_PORT, chunk.data, chunk.length, &written, portMAX_DELAY);
        // Libera la memoria allocata nel callback wsCmdEvent
        free(chunk.data);
        chunk.data = NULL;

        lastChunkMs = millis();
      }

    } else {
      // Coda vuota — controlliamo se il TTS è finito
      RobotState currentState = getState(); 

      if (speechPlaybackActive) {
      //if (currentState == SPEAKING || currentState == PLAYING_MUSIC) {
        // Fine TTS solo se:
        //   1. Il server ha inviato tts_end E la coda è vuota
        //   2. OPPURE timeout di sicurezza (nessun chunk per 5s)
        bool serverSaidEnd = ttsEndReceived;
        bool timedOut = (lastChunkMs > 0) && (millis() - lastChunkMs > TTS_TIMEOUT_MS);

        if (serverSaidEnd || timedOut) {
          if (timedOut && !serverSaidEnd) {
            Serial.println("[SPK] TTS timeout — fine forzata.");
          } else {
            Serial.println("[SPK] TTS completato.");
          }

          vTaskDelay(pdMS_TO_TICKS(100)); // Attendi che l'ultimo buffer DMA dello speaker finisca
          i2s_zero_dma_buffer(I2S_SPK_PORT);// Svuota buffer I2S per evitare audio residuo
          vTaskDelay(pdMS_TO_TICKS(100)); // Altra pausa

          // Reset flags
          ttsPlaying = false;
          ttsEndReceived = false;
          lastChunkMs = 0;

          // *** COOLDOWN: blocca il microfono per evitare che senta l'eco ***
          micEnableAfterMs = millis() + POST_TTS_COOLDOWN_MS;
          speechPlaybackActive = false;
          Serial.printf("[SPK] TTS completato. Mic cooldown %dms.\n", POST_TTS_COOLDOWN_MS);
          if (getState() == SPEAKING) setState(IDLE);
        }
      }
    }

    vTaskDelay(pdMS_TO_TICKS(1));
  }
}


// ─── TASK: STATUS LED ────────────────────────────────────────────────────────
void taskStatusLed(void* param) {
  RobotState lastState = (RobotState)-1;
  uint32_t   tick      = 0;

  Serial.println("[LED Task] Avviato.");

  for (;;) {
    RobotState s = getState();  //accesso thread-safe
    tick++;

    // Se l'utente ha impostato un colore LED, non sovrascrivere
    if (userLedOverride) {
      if (userLedPermanent || (int32_t)(userLedOverrideUntil - millis()) > 0) {
        if (ledEffect != LED_FX_NONE) renderLedEffect();
        lastState = (RobotState)-1;
        vTaskDelay(pdMS_TO_TICKS(ledEffect != LED_FX_NONE ? 30 : 80));
        continue;
      } else {
        userLedOverride = false;
        ledEffect = LED_FX_NONE;
        Serial.println("[LED] Override scaduto, torno a status.");
      }
    }

    // Nessuna connessione → lampeggio rosso
    if (!wsAudioConnected || !wsCmdConnected) {
      uint8_t v = (tick % 8 < 4) ? 15 : 0;
      setLedColor(v, 0, 0);
    } else {
      switch (s) {
        case IDLE:
          // Verde fisso — imposta solo al cambio stato per non flickerare
          if (s != lastState) {
            setLedColor(0, 5, 0);
          }
          break;

        case LISTENING: {
          // Pulsazione blu
          uint8_t v = (uint8_t)(8 + 7 * sin(tick * 0.3f));
          setLedColor(0, 0, v);
          break;
        }

        case PROCESSING: {
          // Arancione pulsante (più visibile di fisso)
          uint8_t v = (uint8_t)(8 + 7 * sin(tick * 0.4f));
          setLedColor(v, (uint8_t)(v / 2), 0);
          break;
        }

        case SPEAKING: {
          // Pulsazione ciano
          uint8_t v = (uint8_t)(8 + 7 * sin(tick * 0.5f));
          setLedColor(0, v, v);
          break;
        }
      }
    }

    lastState = s;
    vTaskDelay(pdMS_TO_TICKS(80));
  }
}

// ─── CONTROLLO MOTORI ────────────────────────────────────────────────────────
/*
 * DRV8871 truth table:
 *   IN1=PWM, IN2=LOW  → Forward
 *   IN1=LOW, IN2=PWM  → Reverse
 *   IN1=LOW, IN2=LOW  → Coast (libero)
 *   IN1=HIGH,IN2=HIGH → Brake (frenata)
 *
 * speed: -255..+255
 *   positivo = avanti
 *   negativo = indietro
 *   0 = brake
 */

void motorSetLeft(int16_t speed) {
  speed = constrain(speed, -255, 255);
  motorSpeedLeft = speed;
  if (speed > 0) {
    ledcWrite(MOT_L_IN1, (uint8_t)speed);
    ledcWrite(MOT_L_IN2, 0);
  } else if (speed < 0) {
    ledcWrite(MOT_L_IN1, 0);
    ledcWrite(MOT_L_IN2, (uint8_t)(-speed));
  } else {
    // Brake
    ledcWrite(MOT_L_IN1, 255);
    ledcWrite(MOT_L_IN2, 255);
  }
}

void motorSetRight(int16_t speed) {
  speed = constrain(speed, -255, 255);
  motorSpeedRight = speed;
  if (speed > 0) {
    ledcWrite(MOT_R_IN1, (uint8_t)speed);
    ledcWrite(MOT_R_IN2, 0);
  } else if (speed < 0) {
    ledcWrite(MOT_R_IN1, 0);
    ledcWrite(MOT_R_IN2, (uint8_t)(-speed));
  } else {
    ledcWrite(MOT_R_IN1, 255);
    ledcWrite(MOT_R_IN2, 255);
  }
}

void motorStop() {
  motorSetLeft(0);
  motorSetRight(0);
  motorsRunning = false;
  motorStopTime = 0;
  motorDirection = MOT_DIR_STOP;
  Serial.println("[MOT] Stop.");
}

void motorForward(uint8_t speed) {
  // Check preventivo ultrasuoni prima di partire
  xSemaphoreTake(usMutex, portMAX_DELAY);
  float dist = usState.filteredDistanceCm;
  bool obstacle = usState.obstacleDetected;
  xSemaphoreGive(usMutex);
  
  if (obstacle || (dist > 0 && dist <= US_ANTICOLLISION_CM)) {
    Serial.printf("[MOT] Avanti BLOCCATO — ostacolo a %.1f cm!\n", dist);
    if (wsCmdConnected) {
      char payload[128];
      snprintf(payload, sizeof(payload),
        "{\"event\":\"move_blocked\",\"reason\":\"obstacle\",\"distance_cm\":%.1f}", dist);
      enqueueCmdMessage(payload);
    }
    return;  // Non muovere!
  }

  motorSetLeft(speed);
  motorSetRight(speed);
  motorsRunning = true;
  motorDirection = MOT_DIR_FORWARD;
  Serial.printf("[MOT] Avanti @ %d\n", speed);
}

void motorBackward(uint8_t speed) {
  motorSetLeft(-speed);
  motorSetRight(-speed);
  motorsRunning = true;
  motorDirection = MOT_DIR_BACKWARD;
  Serial.printf("[MOT] Indietro @ %d\n", speed);
}

void motorTurnLeft(uint8_t speed) {
  // Ruota sinistro indietro, destro avanti
  motorSetLeft(-speed);
  motorSetRight(speed);
  motorsRunning = true;
  motorDirection = MOT_DIR_TURN;
  Serial.printf("[MOT] Gira sinistra @ %d\n", speed);
}

void motorTurnRight(uint8_t speed) {
  // Ruota sinistro avanti, destro indietro
  motorSetLeft(speed);
  motorSetRight(-speed);
  motorsRunning = true;
  motorDirection = MOT_DIR_TURN;
  Serial.printf("[MOT] Gira destra @ %d\n", speed);
}

// ─── TASK: MOTOR WATCHDOG ────────────────────────────────────────────────────
/*
 * Controlla:
 * 1. Timeout durata: ferma i motori dopo duration_ms
 * 2. Sicurezza: ferma se perde connessione WebSocket
 */
void taskMotorWatchdog(void* param) {
  Serial.println("[MOT Task] Avviato.");

  for (;;) {
    exploreWatchdog();
    if (motorsRunning) {
      // Check timeout durata
      if (motorStopTime > 0 && millis() >= motorStopTime) {
        lastWatchdogStop = "timeout";
        Serial.println("[MOT] Timeout durata raggiunto.");
        motorStop();

        // Notifica server
        if (wsCmdConnected) {
          enqueueCmdMessage("{\"event\":\"motor_timeout\"}");
        }
      }

      // Sicurezza: ferma se disconnesso
      if (!wsCmdConnected) {
        lastWatchdogStop = "disconnected";
        Serial.println("[MOT] Disconnesso — stop sicurezza!");
        motorStop();
      }
    }

    vTaskDelay(pdMS_TO_TICKS(20));
  }
}

// ─── TASK: BUMPER MONITOR ────────────────────────────────────────────────────
/*
 * Monitora i bumper con debounce.
 * Se un bumper viene premuto:
 *   1. Ferma immediatamente i motori
 *   2. Breve retromarcia per allontanarsi dall'ostacolo
 *   3. Notifica il server
 */
void taskBumperMonitor(void* param) {
  Serial.println("[BUMP Task] Avviato.");

  bool lastLeft  = false;
  bool lastRight = false;

  for (;;) {
    bool curLeft  = digitalRead(BUMPER_LEFT_PIN) == HIGH;
    bool curRight = digitalRead(BUMPER_RIGHT_PIN) == HIGH;
    uint32_t now  = millis();

    // ── Bumper sinistro ──────────────────────────────────────────────────
    if (curLeft && !lastLeft && (now - lastBumperLeftMs > BUMPER_DEBOUNCE_MS)) {
      lastBumperLeftMs = now;
      Serial.println("[BUMP] LEFT premuto!");

      // Durante l'esplorazione il contatto termina la missione.
      if (explorePhysicalStop("bumper")) {
        if (wsCmdConnected) enqueueCmdMessage("{\"event\":\"bumper_hit\",\"side\":\"left\"}");
        lastLeft = curLeft; lastRight = curRight;
        vTaskDelay(pdMS_TO_TICKS(10));
        continue;
      }
      bumperRecoveryActive = true;
      // Stop immediato
      motorStop();

      // Breve retromarcia + gira a destra per evitare ostacolo
      motorBackward(150);
      vTaskDelay(pdMS_TO_TICKS(300));
      motorTurnRight(150);
      vTaskDelay(pdMS_TO_TICKS(400));
      motorStop();
      bumperRecoveryActive = false;

      // LED flash rosso
      ledFlash(255, 0, 0, 2000);

      // Notifica server
      if (wsCmdConnected) {
        enqueueCmdMessage("{\"event\":\"bumper_hit\",\"side\":\"left\"}");
      }
    }

    // ── Bumper destro ────────────────────────────────────────────────────
    if (curRight && !lastRight && (now - lastBumperRightMs > BUMPER_DEBOUNCE_MS)) {
      lastBumperRightMs = now;
      Serial.println("[BUMP] RIGHT premuto!");

      // Durante l'esplorazione il contatto termina la missione.
      if (explorePhysicalStop("bumper")) {
        if (wsCmdConnected) enqueueCmdMessage("{\"event\":\"bumper_hit\",\"side\":\"right\"}");
        lastLeft = curLeft; lastRight = curRight;
        vTaskDelay(pdMS_TO_TICKS(10));
        continue;
      }
      bumperRecoveryActive = true;
      // Stop immediato
      motorStop();

      // Breve retromarcia + gira a sinistra per evitare ostacolo
      motorBackward(150);
      vTaskDelay(pdMS_TO_TICKS(300));
      motorTurnLeft(150);
      vTaskDelay(pdMS_TO_TICKS(400));
      motorStop();
      bumperRecoveryActive = false;

      // LED flash rosso
      ledFlash(255, 0, 0, 2000);

      // Notifica server
      if (wsCmdConnected) {
        enqueueCmdMessage("{\"event\":\"bumper_hit\",\"side\":\"right\"}");
      }
    }

    lastLeft  = curLeft;
    lastRight = curRight;

    vTaskDelay(pdMS_TO_TICKS(10));  // polling 100Hz
  }
}

// ─── SETUP SENSORI I2C ───────────────────────────────────────────────────────
void setupSensors() {
  analogReadResolution(12);
  // Inizializza i canali ADC prima di abilitare i pull-up RTC.
  analogRead(FLOOR_LEFT_PIN);
  analogRead(FLOOR_RIGHT_PIN);
  analogSetPinAttenuation(FLOOR_LEFT_PIN, ADC_11db);
  analogSetPinAttenuation(FLOOR_RIGHT_PIN, ADC_11db);
  rtc_gpio_pullup_en((gpio_num_t)FLOOR_LEFT_PIN);
  rtc_gpio_pullup_en((gpio_num_t)FLOOR_RIGHT_PIN);
  Wire.begin(I2C_SDA, I2C_SCL);
  Serial.println("[SENS] Inizializzazione I2C...");

  // Crea mutex per accesso thread-safe ai dati sensori
  sensorMutex = xSemaphoreCreateMutex();

  // Inizializza BMP280
  if (!bmp.begin(BMP280_ADDR)) {
    diagBmpInitOk = false;
    Serial.println("[SENS] ERRORE: BMP280 non trovato!");
  } else {
    diagBmpInitOk = true;
    bmp.setSampling(Adafruit_BMP280::MODE_NORMAL,
                    Adafruit_BMP280::SAMPLING_X2,
                    Adafruit_BMP280::SAMPLING_X16,
                    Adafruit_BMP280::FILTER_X16,
                    Adafruit_BMP280::STANDBY_MS_500);
    Serial.println("[SENS] BMP280 pronto.");
  }

  // Inizializza MPU6500
  if (!mpu.init()) {
    diagImuInitOk = false;
    Serial.println("[SENS] ERRORE: MPU6500 non trovato!");
  } else {
    diagImuInitOk = true;
    Serial.println("[SENS] MPU6500 pronto. Calibrazione...");
    
    // Configura range per migliore sensibilità ai tap
    mpu.setAccRange(MPU6500_ACC_RANGE_4G);   // ±4g: buon compromesso
    mpu.setGyrRange(MPU6500_GYRO_RANGE_500); // ±500°/s

    delay(1000); // Attendi che il robot sia fermo
    mpu.autoOffsets();
    
    Serial.println("[SENS] MPU6500 calibrato e configurato.");
  }
  
  // Inizializza stato
  memset((void*)&sensorState, 0, sizeof(SensorState));
}

// Test non invasivo basato su inizializzazione, freschezza e plausibilità
// delle letture; gli ultrasuoni devono avere un eco valido (2-400 cm).
void runDiagnostics() {
  uint32_t now = millis();
  float temp = NAN, pressure = NAN, ax = NAN, ay = NAN, az = NAN;
  bool bmpOk = diagBmpInitOk && diagLastBmpSampleMs && (now - diagLastBmpSampleMs < 5000);
  bool imuOk = diagImuInitOk && diagLastImuSampleMs && (now - diagLastImuSampleMs < 1000);
  if (sensorMutex && xSemaphoreTake(sensorMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
    temp = sensorState.temperature; pressure = sensorState.pressure;
    ax = sensorState.accelX; ay = sensorState.accelY; az = sensorState.accelZ;
    xSemaphoreGive(sensorMutex);
  }
  bmpOk = bmpOk && isfinite(temp) && temp > -40 && temp < 85 && isfinite(pressure) && pressure > 300 && pressure < 1100;
  float accelMag = sqrtf(ax * ax + ay * ay + az * az);
  imuOk = imuOk && isfinite(accelMag) && accelMag > 0.2f && accelMag < 4.5f;
  float distance = -1.0f;
  bool usFresh = false;
  if (usMutex && xSemaphoreTake(usMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
    distance = usState.distanceCm;
    xSemaphoreGive(usMutex);
    usFresh = diagLastUsSampleMs && (now - diagLastUsSampleMs < 2000);
  }
  bool usOk = diagUsInitOk && usFresh && distance >= 2.0f && distance <= US_MAX_DISTANCE_CM;
  bool micOk = diagMicInitOk && diagLastMicSampleMs && (now - diagLastMicSampleMs < 2000)
               && isfinite(diagMicRms) && diagMicRms >= 0 && diagMicRms < 32767;
  bool allOk = bmpOk && imuOk && usOk && micOk;
  float safeTemp = isfinite(temp) ? temp : -999.0f;
  float safePressure = isfinite(pressure) ? pressure : -1.0f;
  float safeAccel = isfinite(accelMag) ? accelMag : -1.0f;
  float safeMicRms = isfinite(diagMicRms) ? (float)diagMicRms : -1.0f;
  char report[256];
  snprintf(report, sizeof(report),
    "{\"event\":\"diagnostic_report\",\"ok\":%s,\"bmp280\":%s,\"imu\":%s,\"ultrasonic\":%s,\"microphone\":%s,\"temp\":%.1f,\"pressure\":%.1f,\"accel_g\":%.2f,\"distance_cm\":%.1f,\"mic_rms\":%.0f}",
    allOk ? "true" : "false", bmpOk ? "true" : "false", imuOk ? "true" : "false",
    usOk ? "true" : "false", micOk ? "true" : "false", safeTemp, safePressure, safeAccel, distance, safeMicRms);
  Serial.printf("[DIAG] %s\n", report);
  enqueueCmdMessage(report);
}

// ─── TASK: LETTURA SENSORI ───────────────────────────────────────────────────
/*
 * Questo task fa DUE cose a frequenze diverse:
 *   - Ogni 100ms: legge accelerometro/giroscopio per rilevare eventi rapidi
 *   - Ogni 1000ms: legge anche BMP280 e invia report completo al server
 *
 * Eventi rilevati localmente (bassa latenza):
 *   - TAP: picco improvviso di accelerazione
 *   - TILT: inclinazione eccessiva sostenuta
 *   - FREEFALL: accelerazione vicina a 0 (caduta)
 */

void taskSensors(void* param) {
  Serial.println("[SENS Task] Avviato.");

  uint32_t lastReportMs = 0;
  uint32_t lastReadMs = 0;
  float lastAccelMag = 1.0f; 
  
  // Buffer per media mobile (smoothing)
  float accelHistory[5] = {1.0f, 1.0f, 1.0f, 1.0f, 1.0f};
  uint8_t histIdx = 0;
  
  // Stato locale per rilevamento eventi
  bool wasTilted = false;
  uint32_t tiltStartMs = 0;
  uint32_t freefallStartMs = 0;
  bool wasInFreefall = false;

  for (;;) {
    uint32_t now = millis();

    // ══════════════════════════════════════════════════════════════════════════
    // LETTURA RAPIDA
    // ══════════════════════════════════════════════════════════════════════════
    if (now - lastReadMs >= SENSOR_READ_INTERVAL_MS) {
      lastReadMs = now;

      uint16_t floorLeft = analogRead(FLOOR_LEFT_PIN);
      uint16_t floorRight = analogRead(FLOOR_RIGHT_PIN);
      xSemaphoreTake(sensorMutex, portMAX_DELAY);
      sensorState.floorLeftRaw = floorLeft;
      sensorState.floorRightRaw = floorRight;
      xSemaphoreGive(sensorMutex);

      // Lettura MPU6500
      xyzFloat gValue = mpu.getGValues();
      xyzFloat gyr = mpu.getGyrValues();

      float ax = gValue.x;
      float ay = gValue.y;
      float az = gValue.z;
      float gx = gyr.x;
      float gy = gyr.y;
      float gz = gyr.z;
      diagLastImuSampleMs = now;

      // ── INTEGRAZIONE YAW (per scansione 360°) ─────────────────────────
      // Integra il giroscopio Z per ottenere l'heading approssimato
      // dt = SENSOR_READ_INTERVAL_MS / 1000.0
      float dt = SENSOR_READ_INTERVAL_MS / 1000.0f;
      // Dead-zone: ignora rotazioni sotto 1°/s (drift tipico)
      #define GYRO_DEADZONE 0.3f
      float gz_filtered = (fabsf(gz) > GYRO_DEADZONE) ? gz : 0.0f;
      imuYawDeg += gz_filtered * dt;
      // Normalizza a 0-360
      while (imuYawDeg >= 360.0f) imuYawDeg -= 360.0f;
      while (imuYawDeg < 0.0f) imuYawDeg += 360.0f;



      // Magnitudine accelerazione totale
      float accelMag = sqrtf(ax * ax + ay * ay + az * az);

      // Media mobile per filtrare rumore
      accelHistory[histIdx] = accelMag;
      histIdx = (histIdx + 1) % 5;
      float avgMag = 0;
      for (int i = 0; i < 5; i++) avgMag += accelHistory[i];
      avgMag /= 5.0f;

      // Calcolo angoli di inclinazione (gradi)
      float tiltX = atan2f(ay, sqrtf(ax * ax + az * az)) * 57.2958f;
      float tiltY = atan2f(ax, sqrtf(ay * ay + az * az)) * 57.2958f;

      // ── TAP DETECTION ──────────────────────────────────────────────────
      // Un "tap" è un picco improvviso: magnitudine molto sopra 1g
      float deltaAccel = fabsf(accelMag - lastAccelMag);
      // float deviation = fabsf(accelMag - avgMag);
      // bool tapNow = (accelMag > TAP_THRESHOLD) && 
      //               (deviation > 0.8f) &&
      //               (now - sensorState.lastTapMs > TAP_COOLDOWN_MS);
      bool tapNow = (deltaAccel > 0.5f) &&       // Variazione improvvisa
                    (accelMag > TAP_THRESHOLD) && // Supera la soglia minima (es. 1.5f)
                    (now - sensorState.lastTapMs > TAP_COOLDOWN_MS);


      if (tapNow) {
        Serial.printf("[SENS] 🤜 TAP rilevato! Intensità: %.2fg (delta: %.2f)\n", 
                      accelMag, deltaAccel);

        xSemaphoreTake(sensorMutex, portMAX_DELAY);
        sensorState.tapDetected = true;
        sensorState.tapIntensity = accelMag;
        sensorState.lastTapMs = now;
        xSemaphoreGive(sensorMutex);

        // Invia evento immediatamente al server
        if (wsCmdConnected) {
          char payload[128];
          snprintf(payload, sizeof(payload),
            "{\"event\":\"tap_detected\",\"intensity\":%.2f,\"accel\":{\"x\":%.2f,\"y\":%.2f,\"z\":%.2f}}",
            accelMag, ax, ay, az);
          enqueueCmdMessage(payload);
        }

        // Feedback visivo immediato
        ledFlash(255, 100, 0, 1500);  // arancione flash
      }
      // Aggiorna il valore per il prossimo ciclo (mettilo subito dopo l'if del tapNow)
      lastAccelMag = accelMag;

      // ── TILT DETECTION ─────────────────────────────────────────────────
      bool isTilted = (fabsf(tiltX) > TILT_THRESHOLD_DEG) || 
                      (fabsf(tiltY) > TILT_THRESHOLD_DEG);

      if (isTilted && !wasTilted) {
        tiltStartMs = now;
      }

      if (isTilted && (now - tiltStartMs > TILT_SUSTAINED_MS) && !sensorState.tiltAlert) {
        Serial.printf("[SENS] ⚠️ TILT eccessivo! X=%.1f° Y=%.1f°\n", tiltX, tiltY);

        xSemaphoreTake(sensorMutex, portMAX_DELAY);
        sensorState.tiltAlert = true;
        xSemaphoreGive(sensorMutex);

        // Invia evento al server
        if (wsCmdConnected) {
          char payload[128];
          snprintf(payload, sizeof(payload),
            "{\"event\":\"tilt_alert\",\"angle_x\":%.1f,\"angle_y\":%.1f}",
            tiltX, tiltY);
          enqueueCmdMessage(payload);
        }

        // Feedback: LED rosso lampeggiante
        ledFlash(255, 0, 0, 3000);
      }

      // Reset tilt quando torna in posizione
      if (!isTilted && sensorState.tiltAlert) {
        xSemaphoreTake(sensorMutex, portMAX_DELAY);
        sensorState.tiltAlert = false;
        xSemaphoreGive(sensorMutex);

        if (wsCmdConnected) {
          enqueueCmdMessage("{\"event\":\"tilt_recovered\"}");
        }

        if (!userLedPermanent) userLedOverride = false;
        Serial.println("[SENS] ✓ Inclinazione recuperata.");
      }
      wasTilted = isTilted;

      // ── FREEFALL DETECTION ─────────────────────────────────────────────
      bool inFreefall = (accelMag < FREEFALL_THRESHOLD);

      if (inFreefall && !wasInFreefall) {
        freefallStartMs = now;
      }

      if (inFreefall && (now - freefallStartMs > FREEFALL_DURATION_MS) && !sensorState.freefallDetected) {
        Serial.println("[SENS] 🆘 CADUTA LIBERA rilevata!");

        xSemaphoreTake(sensorMutex, portMAX_DELAY);
        sensorState.freefallDetected = true;
        xSemaphoreGive(sensorMutex);

        // Stop motori per sicurezza
        motorStop();
        ledFlash(255, 0, 0, 5000);

        // La sicurezza locale non dipende dalla rete o dallo stato della coda.
        if (wsCmdConnected) {
          enqueueCmdMessage("{\"event\":\"freefall_detected\"}");
        }
      }

      if (!inFreefall && sensorState.freefallDetected) {
        xSemaphoreTake(sensorMutex, portMAX_DELAY);
        sensorState.freefallDetected = false;
        xSemaphoreGive(sensorMutex);
        Serial.println("[SENS] ✓ Caduta terminata (impatto o recupero).");
      }
      wasInFreefall = inFreefall;

      // ── AGGIORNA STATO CONDIVISO ───────────────────────────────────────
      xSemaphoreTake(sensorMutex, portMAX_DELAY);
      sensorState.accelX = ax;
      sensorState.accelY = ay;
      sensorState.accelZ = az;
      sensorState.gyroX = gx;
      sensorState.gyroY = gy;
      sensorState.gyroZ = gz;
      sensorState.accelMagnitude = accelMag;
      sensorState.tiltAngleX = tiltX;
      sensorState.tiltAngleY = tiltY;
      xSemaphoreGive(sensorMutex);
    }

    // ══════════════════════════════════════════════════════════════════════════
    // REPORT PERIODICO (ogni 1s)
    // ══════════════════════════════════════════════════════════════════════════
    if (now - lastReportMs >= SENSOR_REPORT_INTERVAL_MS) {
      lastReportMs = now;

      if (wsCmdConnected) {
        // Lettura BMP280 (lenta, 1Hz è sufficiente)
        float temp = bmp.readTemperature() + TEMP_OFFSET;
        float press = bmp.readPressure() / 100.0F; 
        if (isfinite(temp) && isfinite(press)) diagLastBmpSampleMs = now;

        xSemaphoreTake(sensorMutex, portMAX_DELAY);
        sensorState.temperature = temp;
        sensorState.pressure = press;
        float ax = sensorState.accelX;
        float ay = sensorState.accelY;
        float az = sensorState.accelZ;
        float gx = sensorState.gyroX;
        float gy = sensorState.gyroY;
        float gz = sensorState.gyroZ;
        float tiltX = sensorState.tiltAngleX;
        float tiltY = sensorState.tiltAngleY;
        float mag = sensorState.accelMagnitude;
        unsigned int floorLeft = sensorState.floorLeftRaw;
        unsigned int floorRight = sensorState.floorRightRaw;
        xSemaphoreGive(sensorMutex);

        // Payload JSON completo
        char payload[384];
        snprintf(payload, sizeof(payload),
          "{\"event\":\"sensor_data\","
          "\"temp\":%.1f,\"press\":%.1f,"
          "\"accel\":{\"x\":%.2f,\"y\":%.2f,\"z\":%.2f,\"mag\":%.2f},"
          "\"gyro\":{\"x\":%.1f,\"y\":%.1f,\"z\":%.1f},"
          "\"tilt\":{\"x\":%.1f,\"y\":%.1f},"
          "\"yaw\":%.1f,"
          "\"floor\":{\"left\":%u,\"right\":%u},"
           "\"state\":{\"tap\":%s,\"tilt\":%s,\"freefall\":%s}}",
          temp, press,
          ax, ay, az, mag,
          gx, gy, gz,
          tiltX, tiltY,
          imuYawDeg,
          floorLeft, floorRight,
          sensorState.tapDetected ? "true" : "false",
          sensorState.tiltAlert ? "true" : "false",
          sensorState.freefallDetected ? "true" : "false");

        enqueueCmdTelemetry(payload);

        // Snapshot periodico per mantenere allineato il gemello digitale.
        sendRobotTwinState();

        // Reset flag tap dopo il report (evento one-shot)
        xSemaphoreTake(sensorMutex, portMAX_DELAY);
        sensorState.tapDetected = false;
        xSemaphoreGive(sensorMutex);
      }
    }

    vTaskDelay(pdMS_TO_TICKS(20)); // 50Hz loop interno, eventi controllati dai timer
  }
}


// ─── UTILITY ─────────────────────────────────────────────────────────────────
int16_t computeRMS(int16_t* samples, size_t count) {
  if (count == 0) return 0;
  int64_t sum = 0;
  for (size_t i = 0; i < count; i++) {
    sum += (int64_t)samples[i] * samples[i];
  }
  return (int16_t)sqrt((double)(sum / count));
}
