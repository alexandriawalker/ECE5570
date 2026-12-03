// ;--------------------------------------------
// ; Title: AI-Powered Smart Pet Feeding and Health Monitoring
// ;--------------------------------------------
// ; Program Detail:
// ;--------------------------------------------
// ; Purpose: ESP8266 weighs a food bowl with a hacked scale (HX711), detects the
// ;          pet with an IR sensor, finds REFILL and ATE events and sends
// ;          <duration, ATE, code> to a PHP/MySQL server. The OLED shows the last
// ;          operation, the red LED warns when the bowl is empty and the yellow
// ;          LED blinks when the server reports a Gemini warning.
// ;
// ; Inputs: D1/D2 - HX711 (SCK/DT), D6 - IR sensor, D7 - Refill button, USB serial
// ; Outputs: D3/D4 - OLED (SCL/SDA), D8 - Red LED, D0 - Yellow LED,
// ;          HTTP to the PHP server, USB terminal
// ; Date: 11/29/2026
// ; Compiler: VS Code with PlatformIO
// ; Author: Alexandria Walker
// ; Versions:
// ;           V1 - calibrated avoid sensor
// ;           V2 - displayed OLED
// ;           V3 - incorporated red LED, yellow LED, and button press
// ;           V4 - Added Hx711 and load cells
// ;           V5 - changed load cell as it was not reading correctly and needed more monitoring to debug the problem
// ;           V6 - Finalized HX711 and load cell - calibrates and is well within +/-5%
// ;           V7 - Changed OLED, both LED's, avoid sensor, and load cell readings to fit the assignment requirements
// ;           V8 - connected ESP to the php and database
// ;           V9 - button: short tap = REFILL, hold 3 s then release = zero the scale
// ;           V10 - calibrate from the website (calibrate.php / PFCalibrate table)


// ; -------------------------------------------
// ; File Dependencies
// ; -------------------------------------------
#include <Arduino.h>
#include <Wire.h>
#include <EEPROM.h>
#include <math.h>
#include <ESP8266WiFi.h>
#include <ESP8266HTTPClient.h>
#include <WiFiClient.h>
#include <WiFiClientSecure.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <HX711.h>

// ; -------------------------------------------
// ; WiFi Connection
// ; -------------------------------------------
const char* ssid     = "WIFI";
const char* password = "PASSWORD";

// ; -------------------------------------------
// ; Server Connection (use the exact URL, http:// or https://)
// ; -------------------------------------------
const char* recordUrl = "https://ece570iotaw.com/Assignment7.php";
const char* statusUrl = "https://ece570iotaw.com/Assignment7.php?status=1";
const char* calUrl    = "https://ece570iotaw.com/calibrate.php";  

// ; -------------------------------------------
// ; Definitions
// ; -------------------------------------------
// ; ESP Pins
#define HX711_DT_PIN   D2
#define HX711_SCK_PIN  D1
#define IR_PIN         D6       // IR sensor output is LOW when the pet is detected
#define BUTTON_PIN     D7
#define RED_LED_PIN    D8
#define YELLOW_LED_PIN D0
#define OLED_SDA       D4
#define OLED_SCL       D3
// ; Button default setting (button module output goes HIGH when pressed)
#define BUTTON_PRESSED HIGH
// ; OLED
#define OLED_ADDR          0x3C      // 7-bit address (NOT 0x78)
#define SCREEN_W           128
#define SCREEN_H           64
#define OP_HOLD_MS         4000UL    // show ATE / REFILL this long before NO FOOD can replace it
#define OLED_REFRESH_MS    250UL
// ; Scale
#define FILTER_SIZE        5         // moving average length
#define STABLE_SIZE        8         // readings that must agree before a weight is "stable"
#define STABLE_BAND_G      1.5       // max spread (g) inside the stable window
#define TARE_SAMPLES       20
#define HX_TIMEOUT_MS      2000UL    // no HX711 data for this long = error
#define SETTLE_TIMEOUT_MS  6000UL    // longest wait for a stable weight
// ; Empty bowl (hysteresis so the LED does not flicker)
#define EMPTY_ON_G         10.0      // red LED ON below this
#define EMPTY_OFF_G        13.0      // red LED OFF above this
// ; Feeding session
#define DEBOUNCE_MS        50UL      // IR state must be steady this long
#define INACTIVITY_MS      5000UL    // no pet for this long ends the session
#define ATE_MIN_G          2.0       // smaller drop than this is NO EATING
// ; Button
#define LOCKOUT_MS         300UL     // (no longer used, kept for reference)
#define BUTTON_DEBOUNCE_MS 30UL      // button state must be steady this long
#define ZERO_HOLD_MS       3000UL    // hold the button this long to start zeroing
#define ZERO_DELAY_MS      1000UL    // zero this long AFTER the ZEROING screen appears
// ; Network
#define WIFI_TIMEOUT_MS    15000UL   // first connection attempt at power-up
#define WIFI_RETRY_MS      10000UL   // wait between reconnect attempts
#define HTTP_TIMEOUT_MS    5000
#define SEND_RETRY_MS      5000UL    // wait before resending a failed record
#define STATUS_POLL_MS     15000UL   // ask the server for the Gemini warning
#define CAL_POLL_MS        20000UL   // check the calibration page this often
#define CAL_POLL_FAST_MS   3000UL    // ...and this often while calibration mode is ON
#define BLINK_MS           400UL     // yellow LED blink period
#define QUEUE_SIZE         10        // records kept while Wi-Fi or the server is down
// ; Calibration storage (EEPROM emulation in flash)
#define CAL_MAGIC          0x50455432UL

// ; -------------------------------------------
// ; Objects
// ; -------------------------------------------
Adafruit_SSD1306 display(SCREEN_W, SCREEN_H, &Wire, -1);
HX711 scale;
WiFiClient plainClient;
WiFiClientSecure secureClient;

// ; -------------------------------------------
// ; Types
// ; -------------------------------------------
struct CalData {
  uint32_t magic;
  float    factor;
  long     offset;
  uint8_t  hasOffset;
  uint8_t  hasFactor;
};

struct Record {
  int duration;
  int ate;
  int code;
};

enum Operation { OP_NONE, OP_REFILL, OP_ATE };
enum SessionState { SESSION_IDLE, SESSION_ACTIVE, SESSION_SETTLE };

// ; -------------------------------------------
// ; States
// ; -------------------------------------------
// ; Scale
CalData  cal;
bool     hxOk            = false;
bool     calibrated      = false;
float    filt[FILTER_SIZE];
uint8_t  filtCount       = 0;
uint8_t  filtIdx         = 0;
float    stableBuf[STABLE_SIZE];
uint8_t  stableCount     = 0;
uint8_t  stableIdx       = 0;
float    weightG         = 0.0;     // filtered weight, bowl excluded
bool     weightStable    = false;
float    stableWeightG   = 0.0;     // mean of the stable window
float    foodWeightG     = 0.0;     // last known food weight (tracked internally)
unsigned long lastHxReadMs = 0;

// ; IR sensor
bool     presenceNow     = false;   // debounced
bool     presenceRose    = false;   // set on a new detection, used by detect_session()
bool     lastRawPresence = false;
unsigned long lastRawChangeMs = 0;

// ; Feeding session
SessionState sessionState = SESSION_IDLE;
unsigned long sessionStartMs = 0;
unsigned long lastPresentMs  = 0;
unsigned long settleStartMs  = 0;
float    sessionStartWeightG = 0.0;

// ; Button
int      lastButtonState = LOW;     // debounced state
int      rawButtonState  = LOW;
int      buttonIdle      = LOW;     // pin level when NOT pressed (read at power-up)
unsigned long rawButtonChangeMs = 0;
bool     buttonDown      = false;   // a press is in progress
bool     holdHandled     = false;   // the 3 s hold already triggered a zero
unsigned long buttonDownMs = 0;
bool     buttonEvent     = false;   // short press -> REFILL (used by handle_refill())
bool     zeroPending     = false;   // 3 s hold reached, waiting ZERO_DELAY_MS to zero
unsigned long zeroAtMs   = 0;       // time at which the zero actually happens

// ; LEDs and OLED
bool     bowlEmpty       = false;
bool     yellowWarn      = false;   // Gemini warning from the server
bool     yellowOn        = false;
unsigned long lastBlinkMs = 0;
bool     oledOk          = false;
bool     screenDirty     = true;
unsigned long lastDrawMs = 0;
Operation lastOp         = OP_NONE;
int      lastOpGrams     = 0;
unsigned long lastOpMs   = 0;

// ; Network
bool     wifiUp          = false;
unsigned long lastWifiTryMs = 0;
unsigned long lastStatusMs  = 0;
// ; Website calibration
bool     calMode          = false;  // calibration mode from the website (feeding events paused)
bool     calFirstPoll     = true;   // first poll after power-up
long     calLastCmdDone   = 0;      // last website command this ESP finished
long     calVersionApplied = 0;     // last website calibration version this ESP applied
unsigned long lastCalPollMs = 0;
Record   recordQueue[QUEUE_SIZE];
uint8_t  queueHead       = 0;
uint8_t  queueCount      = 0;
bool     sendFailed      = false;
unsigned long lastSendTryMs = 0;

// ; -------------------------------------------
// ; Function Declarations
// ; -------------------------------------------
void initialize_serial();
void initialize_pins();
void initialize_oled();
void initialize_scale();
void initialize_wifi();
void initialize_server();
void print_wifi_status(int status);
void scan_networks();
void check_wifi();
void read_weight();
void update_stable();
void reset_weight_filters();
float wait_stable_weight(unsigned long timeoutMs);
void read_presence();
void check_switch();
void handle_refill();
void handle_zero();
void detect_session();
void check_warning();
void set_operation(Operation op, int grams);
void draw_centered(const char *text, uint8_t size, int16_t y);
void show_message(const char *line1, const char *line2 = nullptr);
void update_oled();
int  http_request(const char *url, const char *body, String &reply);
void send_record(int duration, int ate, int code);
void flush_queue();
void poll_status();
void poll_calibration();
void update_yellow();
void load_calibration();
void save_calibration();
void tare_bowl();
void calibrate_weight();
void calibrate_multi();
bool wait_for_enter(unsigned long timeoutMs = 120000);
float read_number_from_serial(unsigned long timeoutMs = 60000);
void print_raw();
void print_status();
void check_serial();
void print_help();

// ; -------------------------------------------
// ; Set Up
// ; -------------------------------------------
void setup() {
  initialize_serial();      // first, so the other functions can print messages
  initialize_pins();
  initialize_oled();
  initialize_scale();       // loads the saved offset and calibration (no tare at power-up)
  initialize_wifi();
  initialize_server();
  print_help();
}

// ; -------------------------------------------
// ; Loop Function that only calls other functions
// ; -------------------------------------------
void loop() {
  check_wifi();       // reconnect if Wi-Fi drops
  read_weight();      // new HX711 sample -> filtered and stable weight
  read_presence();    // debounced IR sensor
  check_switch();     // short press = refill, 3 s hold = zero
  handle_zero();      // zero the scale (3 s hold)
  handle_refill();    // REFILL event (short press only)
  detect_session();   // ATE events from IR + weight
  check_warning();    // red LED and NO FOOD
  flush_queue();      // send waiting records
  poll_status();      // ask the server about the Gemini warning
  poll_calibration(); // calibrate from the website
  update_yellow();    // blink the yellow LED
  check_serial();     // calibration and debug commands
  update_oled();
}

// ; -------------------------------------------
// ; Set Up Serial
// ; -------------------------------------------
void initialize_serial() {
  Serial.begin(9600);
  delay(500);
  Serial.println("Starting...");
}

// ; -------------------------------------------
// ; Pin Function
// ; -------------------------------------------
void initialize_pins() {
  pinMode(RED_LED_PIN, OUTPUT);
  pinMode(YELLOW_LED_PIN, OUTPUT);
  digitalWrite(RED_LED_PIN, LOW);      // D8 must be LOW at boot
  digitalWrite(YELLOW_LED_PIN, LOW);
  pinMode(IR_PIN, INPUT);
  pinMode(BUTTON_PIN, INPUT_PULLUP);   // harmless if the module drives the pin itself
  delay(20);                           // let the pin settle
  lastButtonState = digitalRead(BUTTON_PIN);
  rawButtonState  = lastButtonState;
  buttonIdle      = lastButtonState;   // whatever the pin reads at power-up = NOT pressed
  Serial.printf("Button idle level: %s (pressed = the opposite)\n", buttonIdle == HIGH ? "HIGH" : "LOW");

  // IR starts in its current state so a pet already there at power-up is not a new session
  lastRawPresence = (digitalRead(IR_PIN) == LOW);
  presenceNow = lastRawPresence;
  lastRawChangeMs = millis();
}

// ; -------------------------------------------
// ; OLED Set Up Function
// ; -------------------------------------------
void initialize_oled() {
  Wire.begin(OLED_SDA, OLED_SCL);
  oledOk = display.begin(SSD1306_SWITCHCAPVCC, OLED_ADDR);
  if (!oledOk) {
    Serial.println("OLED init FAILED - check wiring/address (0x3C). Continuing without display.");
    return;
  }
  display.clearDisplay();
  display.display();
  show_message("STARTING");
}

// ; -------------------------------------------
// ; Scale Set Up Function
// ; -------------------------------------------
void initialize_scale() {
  EEPROM.begin(64);
  scale.begin(HX711_DT_PIN, HX711_SCK_PIN);
  hxOk = scale.wait_ready_timeout(1000);
  load_calibration();
  lastHxReadMs = millis();

  if (!hxOk) {
    Serial.println("HX711 NOT responding - check DT/SCK/VCC/GND wiring.");
    return;
  }
  if (!calibrated) {
    Serial.println("Scale not calibrated. With the EMPTY bowl send z, then send w.");
    return;
  }
  show_message("STARTING", "weighing food...");
  foodWeightG = wait_stable_weight(SETTLE_TIMEOUT_MS);
  Serial.printf("Food in the bowl at power-up: %.0f g (no tare, no event sent)\n", foodWeightG);
}

// ; -------------------------------------------
// ; WiFi Function
// ; -------------------------------------------
void initialize_wifi() {
  WiFi.persistent(false);        // do not reuse old saved WiFi settings from flash
  WiFi.mode(WIFI_STA);
  WiFi.disconnect();
  delay(100);

  show_message("WIFI", "connecting...");
  Serial.print("Connecting to Wi-Fi: ");
  Serial.println(ssid);
  WiFi.begin(ssid, password);

  unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < WIFI_TIMEOUT_MS) {
    delay(500);
    Serial.print(".");
  }
  Serial.println();

  if (WiFi.status() == WL_CONNECTED) {
    Serial.print("Connected! IP address: ");
    Serial.println(WiFi.localIP());
    Serial.print("RSSI: ");
    Serial.print(WiFi.RSSI());
    Serial.println(" dBm");
  } else {
    print_wifi_status(WiFi.status());
    scan_networks();
    Serial.println("Continuing without Wi-Fi. Events are queued and it keeps retrying.");
  }
  wifiUp = (WiFi.status() == WL_CONNECTED);
  lastHxReadMs = millis();       // the scale was not read while connecting
  screenDirty = true;
}

// ; -------------------------------------------
// ; WiFi Status Print (tells you why it failed)
// ; -------------------------------------------
void print_wifi_status(int status) {
  Serial.print("WiFi failed, status ");
  Serial.print(status);
  Serial.print(": ");
  switch (status) {
    case WL_NO_SSID_AVAIL:   Serial.println("network name not found (check ssid, 2.4 GHz only, hotspot on)"); break;
    case WL_CONNECT_FAILED:  Serial.println("connection failed (usually a wrong password)"); break;
    case WL_WRONG_PASSWORD:  Serial.println("wrong password"); break;
    case WL_DISCONNECTED:    Serial.println("not connected (router did not accept the ESP)"); break;
    case WL_IDLE_STATUS:     Serial.println("still trying"); break;
    default:                 Serial.println("unknown"); break;
  }
}

// ; -------------------------------------------
// ; WiFi Scan (shows what 2.4 GHz networks the ESP can see)
// ; -------------------------------------------
void scan_networks() {
  Serial.println("Scanning for networks...");
  int n = WiFi.scanNetworks();
  if (n <= 0) {
    Serial.println("No networks found.");
    return;
  }
  for (int i = 0; i < n; i++) {
    Serial.print("  ");
    Serial.print(WiFi.SSID(i));
    Serial.print("  (");
    Serial.print(WiFi.RSSI(i));
    Serial.println(" dBm)");
  }
}

// ; -------------------------------------------
// ; Server Set Up Function
// ; -------------------------------------------
void initialize_server() {
  secureClient.setInsecure();               // skip certificate check (fine for class)
  secureClient.setBufferSizes(1024, 512);   // saves RAM on the ESP8266
}

// ; -------------------------------------------
// ; WiFi Check Function (non-blocking)
// ; -------------------------------------------
void check_wifi() {
  bool up = (WiFi.status() == WL_CONNECTED);

  if (up != wifiUp) {
    wifiUp = up;
    screenDirty = true;
    if (up) {
      Serial.print("Wi-Fi connected, IP: ");
      Serial.println(WiFi.localIP());
    } else {
      Serial.println("Wi-Fi lost.");
    }
  }

  if (!up && millis() - lastWifiTryMs >= WIFI_RETRY_MS) {
    lastWifiTryMs = millis();
    Serial.println("Retrying Wi-Fi...");
    WiFi.begin(ssid, password);
  }
}

// ; -------------------------------------------
// ; Scale Functions
// ; -------------------------------------------
void reset_weight_filters() {
  filtCount = 0;
  filtIdx = 0;
  stableCount = 0;
  stableIdx = 0;
  weightStable = false;
}

// Non-blocking: only reads when the HX711 has a sample ready.
void read_weight() {
  unsigned long now = millis();

  if (scale.is_ready()) {
    float g = scale.get_units(1);          // grams, bowl excluded
    lastHxReadMs = now;
    hxOk = true;

    filt[filtIdx] = g;                     // moving average
    filtIdx = (filtIdx + 1) % FILTER_SIZE;
    if (filtCount < FILTER_SIZE) filtCount++;
    float sum = 0;
    for (uint8_t i = 0; i < filtCount; i++) sum += filt[i];
    weightG = sum / filtCount;

    stableBuf[stableIdx] = weightG;        // window used to decide "stable"
    stableIdx = (stableIdx + 1) % STABLE_SIZE;
    if (stableCount < STABLE_SIZE) stableCount++;
    update_stable();
  } else if (now - lastHxReadMs > HX_TIMEOUT_MS) {
    hxOk = false;
    weightStable = false;
  }
}

// Stable = the last STABLE_SIZE filtered readings agree within STABLE_BAND_G.
void update_stable() {
  if (stableCount < STABLE_SIZE) {
    weightStable = false;
    return;
  }
  float lo = stableBuf[0];
  float hi = stableBuf[0];
  float sum = 0;
  for (uint8_t i = 0; i < STABLE_SIZE; i++) {
    if (stableBuf[i] < lo) lo = stableBuf[i];
    if (stableBuf[i] > hi) hi = stableBuf[i];
    sum += stableBuf[i];
  }
  weightStable = ((hi - lo) <= STABLE_BAND_G);
  if (weightStable) stableWeightG = sum / STABLE_SIZE;
}

// Blocks until the weight is stable (or the timeout), then returns it.
float wait_stable_weight(unsigned long timeoutMs) {
  unsigned long start = millis();
  while (millis() - start < timeoutMs) {
    read_weight();
    if (weightStable) return stableWeightG;
    delay(10);                             // also feeds the watchdog
  }
  return weightG;                          // not stable in time, use the filtered value
}

// ; -------------------------------------------
// ; IR Sensor Function (debounced, LOW = pet detected)
// ; -------------------------------------------
void read_presence() {
  bool raw = (digitalRead(IR_PIN) == LOW);
  unsigned long now = millis();

  if (raw != lastRawPresence) {
    lastRawPresence = raw;
    lastRawChangeMs = now;
  }

  if (raw != presenceNow && (now - lastRawChangeMs) >= DEBOUNCE_MS) {
    presenceNow = raw;
    if (presenceNow) {
      presenceRose = true;
      screenDirty = true;
    } else {
      screenDirty = true;
    }
  }
}

// ; -------------------------------------------
// ; Button Function
// ; -------------------------------------------
void check_switch() {
  unsigned long now = millis();
  int raw = digitalRead(BUTTON_PIN);

  if (raw != rawButtonState) {             // raw change, restart debounce timer
    rawButtonState = raw;
    rawButtonChangeMs = now;
  }

  if (raw != lastButtonState && (now - rawButtonChangeMs) >= BUTTON_DEBOUNCE_MS) {
    lastButtonState = raw;
    Serial.printf("Button %s (pin %s)\n", raw != buttonIdle ? "PRESSED" : "released", raw == HIGH ? "HIGH" : "LOW");
    if (raw != buttonIdle) {               // press started
      buttonDown = true;
      holdHandled = false;
      buttonDownMs = now;
    } else if (buttonDown) {               // released
      buttonDown = false;
      if (!holdHandled) {                  // short tap -> refill (a long hold never refills)
        buttonEvent = true;
        Serial.println("Refill button pressed.");
      }
    }
  }

  // held 3 s -> show ZEROING now, the scale zeroes ZERO_DELAY_MS later
  if (buttonDown && !holdHandled && (now - buttonDownMs) >= ZERO_HOLD_MS) {
    holdHandled = true;
    zeroPending = true;
    zeroAtMs = now + ZERO_DELAY_MS;
    Serial.println("Button held 3 s: ZEROING screen, zero in 1 s.");
    screenDirty = true;                    // update_oled() shows ZEROING
  }
}

// ; -------------------------------------------
// ; Refill Function (a REFILL happens ONLY when the button is pressed)
// ; -------------------------------------------
void handle_refill() {
  if (!buttonEvent) {
    return;
  }
  buttonEvent = false;

  if (calMode) {
    Serial.println("Refill ignored: calibration mode is ON.");
    return;
  }
  if (!hxOk || !calibrated) {
    Serial.println("Refill ignored: scale not ready.");
    return;
  }

  sessionState = SESSION_IDLE;             // a refill cancels any session in progress
  presenceRose = false;

  show_message("REFILL", "hold still...");
  reset_weight_filters();                  // wait for fresh readings taken after the press
  float w = wait_stable_weight(SETTLE_TIMEOUT_MS);

  int grams = (int)lroundf(w);
  if (grams < 0) grams = 0;
  foodWeightG = w;
  Serial.printf("REFILL: new food weight %d g\n", grams);

  set_operation(OP_REFILL, grams);
  send_record(-1, grams, -1);

  lastButtonState = digitalRead(BUTTON_PIN);   // ignore anything pressed during the wait
  rawButtonState  = lastButtonState;
  buttonDown      = false;
}

// ; -------------------------------------------
// ; Zero Function (hold the button 3 s with the EMPTY bowl in place)
// ; -------------------------------------------
void handle_zero() {
  if (!zeroPending || (long)(millis() - zeroAtMs) < 0) {
    return;                                // not pending, or the 1 s wait isn't over yet
  }
  zeroPending = false;
  buttonEvent = false;

  sessionState = SESSION_IDLE;             // a zero cancels any session in progress
  presenceRose = false;

  tare_bowl();                             // shows ZEROING, ~2 s, saves offset to flash
  lastHxReadMs = millis();
  screenDirty = true;
}

// ; -------------------------------------------
// ; Feeding Session Function (IR + weight -> ATE)
// ; -------------------------------------------
void detect_session() {
  if (calMode) {                           // website calibration: no feeding events
    sessionState = SESSION_IDLE;
    presenceRose = false;
    return;
  }
  if (!hxOk || !calibrated) {
    if (sessionState != SESSION_IDLE) {
      Serial.println("Session cancelled: scale not ready.");
      sessionState = SESSION_IDLE;
    }
    presenceRose = false;
    return;
  }

  unsigned long now = millis();

  switch (sessionState) {

    case SESSION_IDLE:
      if (presenceRose) {                  // session start: IR sees the pet
        presenceRose = false;
        sessionStartMs = now;
        lastPresentMs = now;
        sessionStartWeightG = foodWeightG;
        sessionState = SESSION_ACTIVE;
        Serial.printf("Session start, food %.0f g\n", sessionStartWeightG);
      } else if (weightStable) {
        foodWeightG = stableWeightG;       // weight changes with no pet are tracked silently
      }
      break;

    case SESSION_ACTIVE:
      presenceRose = false;
      if (presenceNow) {
        lastPresentMs = now;
      } else if (now - lastPresentMs >= INACTIVITY_MS) {   // session end
        settleStartMs = now;
        sessionState = SESSION_SETTLE;
        Serial.println("Pet left, waiting for the weight to settle...");
      }
      break;

    case SESSION_SETTLE:
      if (presenceRose) {                  // pet came back, same session continues
        presenceRose = false;
        lastPresentMs = now;
        sessionState = SESSION_ACTIVE;
        Serial.println("Pet came back, session continues.");
        break;
      }
      if (weightStable || now - settleStartMs >= SETTLE_TIMEOUT_MS) {
        float endWeightG = weightStable ? stableWeightG : weightG;
        int duration = (int)((lastPresentMs - sessionStartMs + 500UL) / 1000UL);
        if (duration < 1) duration = 1;
        float eaten = sessionStartWeightG - endWeightG;

        foodWeightG = endWeightG;
        sessionState = SESSION_IDLE;

        if (eaten >= ATE_MIN_G) {          // IR presence AND the weight went down
          int grams = (int)lroundf(eaten);
          Serial.printf("ATE: %d g in %d s\n", grams, duration);
          set_operation(OP_ATE, grams);
          send_record(duration, grams, 1);
        } else {
          Serial.printf("No eating detected (change %.0f g), nothing sent.\n", eaten);
        }
      }
      break;
  }
}

// ; -------------------------------------------
// ; Red LED Function (empty bowl, with hysteresis)
// ; -------------------------------------------
void check_warning() {
  if (!hxOk || !calibrated || !weightStable) {
    return;                                // only decide on a stable weight
  }

  if (!bowlEmpty && stableWeightG < EMPTY_ON_G) {
    bowlEmpty = true;
    digitalWrite(RED_LED_PIN, HIGH);
    screenDirty = true;
    Serial.printf("Bowl EMPTY (%.0f g) -> RED LED ON\n", stableWeightG);
  } else if (bowlEmpty && stableWeightG > EMPTY_OFF_G) {
    bowlEmpty = false;
    digitalWrite(RED_LED_PIN, LOW);
    screenDirty = true;
    Serial.printf("Food available (%.0f g) -> RED LED OFF\n", stableWeightG);
  }
}

// ; -------------------------------------------
// ; OLED Functions
// ; -------------------------------------------
void set_operation(Operation op, int grams) {
  lastOp = op;
  lastOpGrams = grams;
  lastOpMs = millis();
  screenDirty = true;
}

void draw_centered(const char *text, uint8_t size, int16_t y) {
  int16_t x1, y1;
  uint16_t w, h;
  display.setTextSize(size);
  display.getTextBounds(text, 0, 0, &x1, &y1, &w, &h);
  display.setCursor((SCREEN_W - w) / 2, y);
  display.print(text);
}

void show_message(const char *line1, const char *line2) {
  if (!oledOk) return;
  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE);
  draw_centered(line1, 2, line2 ? 16 : 24);
  if (line2) draw_centered(line2, 1, 44);
  display.display();
}

void update_oled() {
  if (!oledOk) return;
  unsigned long now = millis();
  if (!screenDirty && (now - lastDrawMs) < OLED_REFRESH_MS) return;
  screenDirty = false;
  lastDrawMs = now;

  if (zeroPending) {                       // 3 s hold reached: show ZEROING
    show_message("ZEROING", "empty bowl only");
    return;
  }

  char top[24];
  char big[16];
  char bottom[24];

  snprintf(top, sizeof(top), "WiFi:%s IR:%s", wifiUp ? "OK" : "OFF", presenceNow ? "YES" : "NO");

  if (!hxOk) {
    snprintf(big, sizeof(big), "SCALE ERR");
    snprintf(bottom, sizeof(bottom), "check HX711");
  } else if (calMode) {
    float cw = weightG;
    if (fabsf(cw) < 0.5f) cw = 0.0f;
    snprintf(big, sizeof(big), "CAL MODE");
    snprintf(bottom, sizeof(bottom), "Now: %.0f g", cw);
  } else if (!calibrated) {
    snprintf(big, sizeof(big), "CALIBRATE");
    snprintf(bottom, sizeof(bottom), "send z then w");
  } else {
    if (bowlEmpty && (lastOpMs == 0 || (now - lastOpMs) >= OP_HOLD_MS)) {
      snprintf(big, sizeof(big), "NO FOOD");
    } else if (lastOp == OP_REFILL) {
      snprintf(big, sizeof(big), "REFILL");
    } else if (lastOp == OP_ATE) {
      snprintf(big, sizeof(big), "ATE %d g", lastOpGrams);
    } else {
      snprintf(big, sizeof(big), "READY");
    }
    float w = weightG;
    if (fabsf(w) < 0.5f) w = 0.0f;         // avoid "-0"
    snprintf(bottom, sizeof(bottom), "Food: %.0f g", w);
  }

  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE);
  draw_centered(top, 1, 0);
  uint8_t size = (strlen(big) <= 7) ? 3 : 2;
  draw_centered(big, size, size == 3 ? 20 : 24);
  draw_centered(bottom, 1, 56);
  display.display();
}

// ; -------------------------------------------
// ; HTTP Function (body == nullptr -> GET, otherwise POST)
// ; Returns the HTTP code, or a negative number if the request failed.
// ; -------------------------------------------
int http_request(const char *url, const char *body, String &reply) {
  HTTPClient http;
  bool secure = (strncmp(url, "https", 5) == 0);

  if (secure) {
    http.begin(secureClient, url);
  } else {
    http.begin(plainClient, url);
  }
  http.setTimeout(HTTP_TIMEOUT_MS);

  int httpCode;
  if (body != nullptr) {
    http.addHeader("Content-Type", "application/x-www-form-urlencoded");
    httpCode = http.POST(body);
  } else {
    httpCode = http.GET();
  }

  if (httpCode > 0) {
    reply = http.getString();
  }
  http.end();
  return httpCode;
}

// ; -------------------------------------------
// ; Send Record Function (<duration, ATE, code>)
// ; The record waits in a small queue until the server answers HTTP 200.
// ; -------------------------------------------
void send_record(int duration, int ate, int code) {
  if (queueCount >= QUEUE_SIZE) {          // full: drop the oldest record
    queueHead = (queueHead + 1) % QUEUE_SIZE;
    queueCount--;
    Serial.println("Queue full, oldest record dropped.");
  }
  uint8_t tail = (queueHead + queueCount) % QUEUE_SIZE;
  recordQueue[tail].duration = duration;
  recordQueue[tail].ate = ate;
  recordQueue[tail].code = code;
  queueCount++;

  Serial.printf("Record queued: <%d, %d, %d>\n", duration, ate, code);
  sendFailed = false;                      // try right away
  flush_queue();
}

void flush_queue() {
  if (queueCount == 0) return;
  if (sessionState != SESSION_IDLE) return;                       // do not block while the pet is eating
  if (WiFi.status() != WL_CONNECTED) return;
  if (sendFailed && millis() - lastSendTryMs < SEND_RETRY_MS) return;

  lastSendTryMs = millis();
  Record r = recordQueue[queueHead];

  String body = "duration=" + String(r.duration) + "&ate=" + String(r.ate) + "&code=" + String(r.code);
  String reply;
  int httpCode = http_request(recordUrl, body.c_str(), reply);

  if (httpCode == 200) {
    Serial.printf("Server stored <%d, %d, %d>\n", r.duration, r.ate, r.code);
    queueHead = (queueHead + 1) % QUEUE_SIZE;
    queueCount--;
    sendFailed = false;
  } else if (httpCode >= 400 && httpCode < 500) {
    Serial.printf("Server rejected <%d, %d, %d> (HTTP %d), record dropped.\n", r.duration, r.ate, r.code, httpCode);
    queueHead = (queueHead + 1) % QUEUE_SIZE;
    queueCount--;
    sendFailed = false;
  } else {
    if (httpCode >= 300 && httpCode < 400) {
      Serial.println("Server redirected the request - use the exact final URL (https://...).");
    }
    Serial.printf("Send failed (%d %s), will retry.\n", httpCode, HTTPClient::errorToString(httpCode).c_str());
    sendFailed = true;
  }
}

// ; -------------------------------------------
// ; Status Poll Function (Gemini warning from the server)
// ; -------------------------------------------
void poll_status() {
  if (sessionState != SESSION_IDLE || presenceNow) return;        // never during a feeding
  if (WiFi.status() != WL_CONNECTED) return;

  unsigned long now = millis();
  if (lastStatusMs != 0 && now - lastStatusMs < STATUS_POLL_MS) return;
  lastStatusMs = now;
  if (lastStatusMs == 0) lastStatusMs = 1;

  String reply;
  int httpCode = http_request(statusUrl, nullptr, reply);

  if (httpCode == 200) {
    reply.trim();
    bool warn = (reply == "1");
    if (warn != yellowWarn) {
      yellowWarn = warn;
      Serial.println(warn ? "Gemini warning ON -> YELLOW LED blinking" : "Gemini status normal -> YELLOW LED OFF");
    }
  } else {
    Serial.printf("Status poll failed (%d)\n", httpCode);
  }
}

// ; -------------------------------------------
// ; Yellow LED Function (blinks without delay())
// ; -------------------------------------------
// ; -------------------------------------------
// ; Website calibration (calibrate.php + PFCalibrate table)
// ; -------------------------------------------
String csv_field(const String &s, int idx) {
  int start = 0;
  for (int i = 0; i < idx; i++) {
    start = s.indexOf(',', start);
    if (start < 0) return "";
    start++;
  }
  int end = s.indexOf(',', start);
  if (end < 0) end = s.length();
  String f = s.substring(start, end);
  f.trim();
  return f;
}

void apply_server_calibration(float factor, long offset) {
  scale.set_scale(factor);
  scale.set_offset(offset);
  cal.factor = factor;
  cal.offset = offset;
  cal.hasFactor = 1;
  cal.hasOffset = 1;
  save_calibration();
  reset_weight_filters();
  lastHxReadMs = millis();
  Serial.printf("New calibration from the website: factor %.4f, offset %ld (saved to flash)\n", factor, offset);
  show_message("CALIBRATED", "from website");
  delay(1500);
  foodWeightG = wait_stable_weight(SETTLE_TIMEOUT_MS);
  screenDirty = true;
}

// Does one website command ("tare" or "raw") and reports the result. Returns true when the server got it.
bool run_cal_command(const String &cmd, int grams, long id) {
  if (!hxOk) {
    Serial.println("Website command ignored: HX711 not responding.");
    return false;
  }
  String url = String(calUrl) + "?esp=done&id=" + String(id);

  if (cmd == "tare") {
    show_message("ZEROING", "empty bowl only");
    delay(1500);                           // let everything settle first
    tare_bowl();
    url += "&off=" + String(cal.offset);
  } else {                                 // "raw": measure a known weight
    show_message("READING", "hold still");
    delay(1500);
    long raw = scale.read_average(20);
    url += "&raw=" + String(raw);
    Serial.printf("Calibration point: %d g -> raw %ld\n", grams, raw);
  }
  lastHxReadMs = millis();
  screenDirty = true;

  String reply;
  int httpCode = http_request(url.c_str(), nullptr, reply);
  if (httpCode != 200) {
    Serial.printf("Could not report to the website (%d), will try again.\n", httpCode);
    return false;
  }
  return true;
}

void poll_calibration() {
  if (WiFi.status() != WL_CONNECTED) return;
  if (!calMode && (sessionState != SESSION_IDLE || presenceNow)) return;   // never during a feeding

  unsigned long now = millis();
  unsigned long every = calMode ? CAL_POLL_FAST_MS : CAL_POLL_MS;
  if (lastCalPollMs != 0 && now - lastCalPollMs < every) return;
  lastCalPollMs = now;
  if (lastCalPollMs == 0) lastCalPollMs = 1;

  String url = String(calUrl) + "?esp=poll&w=" + String((int)lroundf(weightG)) +
               "&f=" + String(cal.factor, 4) + "&o=" + String(cal.offset);
  if (calFirstPoll) url += "&boot=1";      // tells the server to drop any old command / calibration mode

  String reply;
  int httpCode = http_request(url.c_str(), nullptr, reply);
  if (httpCode != 200) {
    Serial.printf("Calibration poll failed (%d)\n", httpCode);
    return;
  }
  reply.trim();

  // reply: mode,cmd_id,cmd,grams,cal_version,factor,offset
  String cmd = csv_field(reply, 2);
  if (cmd != "none" && cmd != "tare" && cmd != "raw") {
    Serial.println("Calibration poll: unexpected reply, ignored.");
    return;
  }
  bool modeOn   = (csv_field(reply, 0) == "1");
  long cmdId    = csv_field(reply, 1).toInt();
  int  grams    = csv_field(reply, 3).toInt();
  long version  = csv_field(reply, 4).toInt();
  float factor  = csv_field(reply, 5).toFloat();
  long offset   = csv_field(reply, 6).toInt();

  if (modeOn != calMode) {
    calMode = modeOn;
    sessionState = SESSION_IDLE;
    presenceRose = false;
    lastCalPollMs = 0;                     // poll again right away at the new speed
    screenDirty = true;
    Serial.println(calMode ? "Calibration mode ON (from the website): feeding events paused." : "Calibration mode OFF.");
  }

  if (calFirstPoll) {                      // power-up: keep the calibration saved in flash,
    calFirstPoll = false;                  // ignore anything old on the server
    calLastCmdDone = cmdId;
    calVersionApplied = version;
    return;
  }

  if (cmd != "none" && cmdId != calLastCmdDone) {
    if (run_cal_command(cmd, grams, cmdId)) {
      calLastCmdDone = cmdId;
    }
  }

  if (version != calVersionApplied) {
    if (factor != 0.0f) {
      apply_server_calibration(factor, offset);
    }
    calVersionApplied = version;
  }
}

void update_yellow() {
  if (!yellowWarn) {
    if (yellowOn) {
      yellowOn = false;
      digitalWrite(YELLOW_LED_PIN, LOW);
    }
    return;
  }
  if (millis() - lastBlinkMs >= BLINK_MS) {
    lastBlinkMs = millis();
    yellowOn = !yellowOn;
    digitalWrite(YELLOW_LED_PIN, yellowOn ? HIGH : LOW);
  }
}

// ; -------------------------------------------
// ; Calibration Storage
// ; -------------------------------------------
void load_calibration() {
  EEPROM.get(0, cal);
  bool valid = (cal.magic == CAL_MAGIC);
  if (valid && cal.hasFactor && (isnan(cal.factor) || isinf(cal.factor) || fabsf(cal.factor) < 1e-3f)) {
    valid = false;
  }
  if (!valid) {
    cal.magic = CAL_MAGIC;
    cal.factor = 1.0f;
    cal.offset = 0;
    cal.hasOffset = 0;
    cal.hasFactor = 0;
  }
  scale.set_scale(cal.factor);
  scale.set_offset(cal.offset);
  calibrated = (cal.hasOffset && cal.hasFactor);

  if (calibrated) {
    Serial.printf("Loaded calibration: factor %.4f, offset %ld\n", cal.factor, cal.offset);
  } else {
    Serial.println("No complete calibration saved.");
  }
}

void save_calibration() {
  EEPROM.put(0, cal);
  EEPROM.commit();
  calibrated = (cal.hasOffset && cal.hasFactor);
}

// ; -------------------------------------------
// ; Zero the scale with the EMPTY bowl (saved, so power-up never re-tares)
// ; -------------------------------------------
void tare_bowl() {
  if (!hxOk) {
    Serial.println("Cannot zero: HX711 not responding.");
    return;
  }
  Serial.println("Zeroing with the empty bowl, keep the scale still...");
  show_message("ZEROING", "empty bowl only");
  scale.tare(TARE_SAMPLES);
  cal.offset = scale.get_offset();
  cal.hasOffset = 1;
  save_calibration();
  reset_weight_filters();
  foodWeightG = 0.0;
  lastHxReadMs = millis();
  screenDirty = true;
  Serial.printf("Offset saved: %ld\n", cal.offset);
  if (!calibrated) Serial.println("Now place a known weight and send w.");
}

// ; -------------------------------------------
// ; Calibrate with a known weight (type the grams in the terminal)
// ; -------------------------------------------
void calibrate_weight() {
  if (!hxOk) {
    Serial.println("HX711 not responding - check wiring first.");
    return;
  }
  if (!cal.hasOffset) {
    Serial.println("Send z first, with the EMPTY bowl.");
    return;
  }

  Serial.println("Place a KNOWN weight in the bowl, type its weight in grams and press Enter...");
  show_message("CALIBRATE", "type weight (g)");
  float known = read_number_from_serial();
  if (known <= 0.0f) {
    Serial.println("No valid weight entered. Calibration cancelled.");
    screenDirty = true;
    return;
  }

  Serial.printf("Using %.0f g. Reading, hold still...\n", known);
  show_message("READING", "hold still");
  delay(1500);
  long raw = scale.read_average(20);
  float factor = (float)(raw - scale.get_offset()) / known;

  if (fabsf(factor) < 1e-3f || isnan(factor) || isinf(factor)) {
    Serial.println("Bad reading (no change detected). Check load cell wiring.");
    screenDirty = true;
    return;
  }

  scale.set_scale(factor);
  cal.factor = factor;
  cal.hasFactor = 1;
  save_calibration();
  reset_weight_filters();
  lastHxReadMs = millis();
  Serial.printf("Done. Scale factor = %.4f (saved to flash)\n", factor);
  if (factor < 0) {
    Serial.println("Note: factor is negative, so A+/A- are swapped. This is corrected automatically.");
  }
  show_message("CALIBRATED");
  delay(1500);
  foodWeightG = wait_stable_weight(SETTLE_TIMEOUT_MS);
  screenDirty = true;
}

// Reads a number typed in the Serial Monitor (ignores empty lines).
// ; -------------------------------------------
// ; Multi-point calibration: empty bowl + CAL_POINTS known weights, straight-line fit
// ; -------------------------------------------
#define CAL_POINTS 4

bool wait_for_enter(unsigned long timeoutMs) {
  unsigned long start = millis();
  while (millis() - start < timeoutMs) {
    if (Serial.available()) {
      Serial.readStringUntil('\n');
      return true;
    }
    delay(10);
  }
  return false;
}

void calibrate_multi() {
  if (!hxOk) {
    Serial.println("HX711 not responding - check wiring first.");
    return;
  }

  float  grams[CAL_POINTS + 1];
  double raws[CAL_POINTS + 1];
  int n = 0;

  Serial.println("MULTI-POINT CALIBRATION: empty bowl + 4 known weights.");
  Serial.println("Step 0: EMPTY bowl on the scale, keep it still, then press Enter...");
  show_message("CALIBRATE", "empty bowl");
  if (!wait_for_enter()) {
    Serial.println("Timed out. Calibration cancelled.");
    screenDirty = true;
    return;
  }
  show_message("READING", "hold still");
  delay(1500);
  grams[0] = 0.0f;
  raws[0] = (double)scale.read_average(20);
  n = 1;
  Serial.printf("  point 0: 0 g -> raw %.0f\n", raws[0]);

  for (int i = 1; i <= CAL_POINTS; i++) {
    Serial.printf("Weight %d of %d: put a known weight in the bowl (different from the others),\n", i, CAL_POINTS);
    Serial.println("  type the TOTAL grams now in the bowl and press Enter...");
    char title[16];
    snprintf(title, sizeof(title), "WEIGHT %d/%d", i, CAL_POINTS);
    show_message(title, "type grams");
    float known = read_number_from_serial();
    if (known <= 0.0f) {
      Serial.println("No valid weight entered. Calibration cancelled (nothing was changed).");
      screenDirty = true;
      return;
    }
    show_message("READING", "hold still");
    delay(1500);
    grams[n] = known;
    raws[n] = (double)scale.read_average(20);
    Serial.printf("  point %d: %.0f g -> raw %.0f\n", n, known, raws[n]);
    n++;
  }

  // least squares: raw = a + b * grams
  double sx = 0, sy = 0, sxx = 0, sxy = 0;
  for (int i = 0; i < n; i++) {
    sx  += grams[i];
    sy  += raws[i];
    sxx += (double)grams[i] * grams[i];
    sxy += (double)grams[i] * raws[i];
  }
  double d = n * sxx - sx * sx;
  if (fabs(d) < 1e-6) {
    Serial.println("Weights were not different enough. Calibration cancelled.");
    screenDirty = true;
    return;
  }
  double b = (n * sxy - sx * sy) / d;   // counts per gram
  double a = (sy - b * sx) / n;         // counts at 0 g
  float factor = (float)b;

  if (fabsf(factor) < 1e-3f || isnan(factor) || isinf(factor)) {
    Serial.println("Bad readings (no change detected). Check load cell wiring. Nothing was changed.");
    screenDirty = true;
    return;
  }

  long offset = lround(a);
  scale.set_scale(factor);
  scale.set_offset(offset);
  cal.factor = factor;
  cal.offset = offset;
  cal.hasFactor = 1;
  cal.hasOffset = 1;
  save_calibration();
  reset_weight_filters();
  lastHxReadMs = millis();

  Serial.printf("Done. Scale factor = %.4f, offset = %ld (saved to flash)\n", factor, offset);
  Serial.println("Check: known weight -> what the scale now reads");
  for (int i = 0; i < n; i++) {
    float reads = (float)((raws[i] - a) / b);
    float err = reads - grams[i];
    if (grams[i] > 0.0f) {
      Serial.printf("  %5.0f g -> %5.0f g  (%+.0f g, %+.0f%%)\n", grams[i], reads, err, err / grams[i] * 100.0f);
    } else {
      Serial.printf("  %5.0f g -> %5.0f g  (%+.0f g)\n", grams[i], reads, err);
    }
  }
  show_message("CALIBRATED");
  delay(1500);
  foodWeightG = wait_stable_weight(SETTLE_TIMEOUT_MS);
  screenDirty = true;
}

float read_number_from_serial(unsigned long timeoutMs) {
  Serial.setTimeout(timeoutMs);
  unsigned long start = millis();
  float value = 0.0f;
  while (millis() - start < timeoutMs) {
    if (Serial.available()) {
      String s = Serial.readStringUntil('\n');
      s.trim();
      if (s.length() > 0) { value = s.toFloat(); break; }
    }
    delay(10);
  }
  Serial.setTimeout(1000);
  return value;
}

// ; -------------------------------------------
// ; Debug Prints
// ; -------------------------------------------
void print_raw() {
  if (!hxOk) {
    Serial.println("HX711 not responding.");
    return;
  }
  long raw = scale.read_average(5);
  Serial.printf("raw=%ld  offset=%ld  scale=%.4f  grams=%.0f\n",
                raw, scale.get_offset(), scale.get_scale(), weightG);
}

void print_status() {
  Serial.println("--- Status ---");
  Serial.printf("Weight %.0f g (%s), tracked food %.0f g\n", weightG, weightStable ? "stable" : "moving", foodWeightG);
  Serial.printf("Bowl empty: %s, IR: %s, session state: %d\n", bowlEmpty ? "YES" : "no", presenceNow ? "pet" : "clear", (int)sessionState);
  Serial.printf("Wi-Fi: %s, queued records: %u, yellow warning: %s\n", wifiUp ? "up" : "down", queueCount, yellowWarn ? "ON" : "off");
}

// ; -------------------------------------------
// ; USB Serial Function
// ; -------------------------------------------
void check_serial() {
  if (Serial.available() == 0) {
    return;   // nothing typed
  }

  String input = Serial.readStringUntil('\n');
  input.trim();

  if (input == "z") {
    tare_bowl();
  }
  else if (input == "w") {
    calibrate_weight();
  }
  else if (input == "m") {
    calibrate_multi();
  }
  else if (input == "r") {
    print_raw();
  }
  else if (input == "s") {
    print_status();
  }
  else if (input == "rssi") {
    Serial.print("RSSI: ");
    Serial.print(WiFi.RSSI());
    Serial.println(" dBm");
  }
  else if (input == "h") {
    print_help();
  }
}

// ; -------------------------------------------
// ; Serial Print
// ; -------------------------------------------
void print_help() {
  Serial.println("Commands: z = zero (empty bowl), w = calibrate, m = 4-weight calibrate, r = raw, s = status, rssi = signal, h = help");
  Serial.println("Button: short press = REFILL, hold 3 s (empty bowl) = zero");
}