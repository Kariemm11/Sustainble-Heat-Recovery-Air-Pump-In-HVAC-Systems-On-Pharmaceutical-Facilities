/*
  HRAP: 5 fan / blower groups, 4 temperature sensors and a 16x2 I2C LCD (HMI)

  Sensors
    A0  DHT11 (was labelled DHT22)  THE VIAL FILLING ROOM   temperature + humidity
    A1  DHT11                       AFTER AHU               temperature + humidity
    A2  LM35DZ (new)                FRESH AIR ZONE          temperature, 10 mV per degC, 0 to 100 degC
    A3  LM35DZ (new)                AFTER RECOVERY UNIT     temperature

  LM35DZ wiring (flat face towards you, legs down):
    left leg = +Vs -> 5V     middle leg = Vout -> A2 or A3     right leg = GND -> GND
    Keep the leads short. For long leads, add the R-C damper from the LM35 datasheet
    (75 ohm in series with 1 uF, from Vout to GND).

  Heat recovery (Cu plate core, epsilon-NTU):
    dT = effectiveness x (T exhaust - T outdoor),  Q = air density x airflow x cp x |dT|
    T outdoor = the FRESH AIR ZONE reading (default); effectiveness and T exhaust = design values

  Serial Monitor (115200 baud) commands:
    0 ... 9   all fans 0 % ... 90 %
    f         all fans 100 %
    i         print the user inputs
    p         Peltier on / off (simulated process only)
*/

#include <Wire.h>
#include <LiquidCrystal_I2C.h>

// Sensor kinds the sketch can read (used in the sensor table below)
enum SensorType : uint8_t { DHT11_SENSOR, DHT22_SENSOR, LM35DZ_SENSOR };

// Ways to work out the heat recovery (used in user inputs 3b)
enum HrMode : uint8_t { HR_OUTDOOR_FROM_FRESH_AIR, HR_DESIGN_OUTDOOR, HR_BOTH_MEASURED };

struct SensorConfig {
  const char *name;   // label on the LCD and in the Serial Monitor
  uint8_t pin;
  SensorType type;
  float offsetC;      // calibration offset in degC, added to every reading
};

// =====================================================================
//                              USER INPUTS
//          Everything you normally change is in this block.
// =====================================================================

// ---- 0. Simulated process (while a sensor is broken) ----
// true  = the HMI and Serial Monitor show a simulated summer process instead of the sensors
//         (marked * on the sensor screens); fans, ACH, energy, CO2 and heat recovery are
//         worked out from it as usual. Type p in the Serial Monitor to switch the Peltier.
// false = real sensors
const bool SIMULATE_SENSORS = true;
// The process:
//   start-up       Peltier off: the room is warm, the air after the AHU is as warm as after the core
//   Peltier on     the air after the AHU cools and reaches its set range after SIM_PELTIER_COOL_S
//   then           the room follows the supply air slowly, and so does the air after the core
// FRESH AIR ZONE: summer outdoor air, the warmest
const float SIM_FRESH_MIN_C = 34.0;
const float SIM_FRESH_MAX_C = 36.0;
// AFTER RECOVERY UNIT is calculated: T fresh - HR_EFFECTIVENESS x (T fresh - T room)
// AFTER AHU: the Peltier cooler in the AHU
const unsigned long SIM_PELTIER_ON_AT_S = 30;  // the Peltier switches on this long after start-up (s)
const unsigned long SIM_PELTIER_COOL_S  = 60;  // time for the air after the AHU to reach the set range (s)
const float SIM_AHU_MIN_C   = 20.0;            // air after the AHU with the Peltier running (room inlet)
const float SIM_AHU_MAX_C   = 21.0;
const float SIM_FAN_HEAT_C  = 0.5;             // the fans warm the air a little (Peltier off)
// THE VIAL FILLING ROOM
const float SIM_ROOM_START_C        = 25.0;    // room temperature at start-up
const float SIM_ROOM_ABOVE_SUPPLY_C = 1.0;     // the room settles this much above the supply air
const unsigned long SIM_ROOM_LAG_S  = 60;      // how slowly the room follows the supply air (s)
// Humidity (DHT11 rows) and the size of the small random changes
const float SIM_AHU_RH   = 52.0;               // %RH after the AHU
const float SIM_ROOM_RH  = 45.0;               // %RH in the room
const float SIM_RH_SPAN  = 3.0;                // humidity stays within +- this
const float SIM_STEP_C   = 0.3;                // biggest random change per update (degC)
const float SIM_STEP_RH  = 1.0;                // biggest random change per update (%RH)
// Rows of the SENSORS table (first row = 0); fresh air and after recovery are HR_IN_SENSOR / HR_OUT_SENSOR
const uint8_t SIM_AHU_SENSOR  = 2;             // AFTER AHU
const uint8_t SIM_ROOM_SENSOR = 3;             // THE VIAL FILLING ROOM

// ---- 1. Sensors and their names on the HMI ----
// Each row gets its own LCD screen, shown in the order of the rows.
// Rename, re-order, re-pin or calibrate here.
// Names longer than 16 characters scroll along the top line of the LCD.
// Set the A0 sensor to DHT22_SENSOR only if it is replaced with a verified DHT22.
const SensorConfig SENSORS[] = {
  // HMI name                 pin  type            offset degC
  { "FRESH AIR ZONE",         A2,  LM35DZ_SENSOR,  0.0 },  // NEW LM35DZ
  { "AFTER RECOVERY UNIT",    A3,  LM35DZ_SENSOR,  0.0 },  // NEW LM35DZ
  { "AFTER AHU",              A1,  DHT11_SENSOR,   0.0 },  // zone 2
  { "THE VIAL FILLING ROOM",  A0,  DHT11_SENSOR,   0.0 },  // zone 1
};

// ---- 2. LM35DZ settings (from the TI LM35 datasheet, D grade) ----
// Datasheet: 0 mV at 0 degC, +10.0 mV per degC, rated 0 to +100 degC (D grade),
// basic single-supply circuit (+Vs, Vout, GND only) specified from +2 degC,
// supply 4 to 30 V (use the Arduino 5V pin), accuracy +-0.6 degC typical / +-1.5 degC max
// at 25 degC. It drives only ~50 pF of cable directly: for long leads fit the
// 75 ohm + 1 uF R-C damper (Vout to GND). Example: 25 degC = 250 mV.
const float   LM35_MV_PER_C      = 10.0;   // datasheet scale factor (mV per degC)
const float   LM35_ZERO_MV       = 0.0;    // datasheet output at 0 degC (mV)
const float   LM35_MIN_VALID_C   = 2.0;    // datasheet: basic circuit from +2 degC  (below 20 mV = bad read)
const float   LM35_MAX_VALID_C   = 100.0;  // datasheet: D grade up to +100 degC     (above 1000 mV = bad read)
const float   LM35_ADC_REF_VOLTS = 5.00;   // Arduino ADC reference = the 5V pin; measure it with a multimeter
const uint8_t LM35_SAMPLES       = 32;     // readings per update (4 to 64); the lowest and highest quarter are dropped
const unsigned int LM35_SAMPLE_GAP_US = 500; // spreads the readings over ~20 ms to average out fan PWM noise

// ---- 2b. Bad-read filter (all sensors) ----
// One bad read keeps the last good value on the HMI; this many bad reads in a row
// show "Sensor Error!". Set to 1 to show every single bad read.
const uint8_t READ_FAILS_BEFORE_ERROR = 3;

// ---- 3. Room / HVAC calibration (edit to match your enclosure / room) ----
// Theoretical design airflow, sized for a Grade B room (about 40-60 air changes per hour):
// 60 ACH x 0.5 m3 / 60 min = 0.5 m3/min at 100 % fan speed. ACH stays Grade B down to 67 % fans.
const float MAX_AIRFLOW_M3_MIN = 0.5;    // design airflow at 100 % fan speed (m3/min) = 30 m3/h
const float ROOM_VOLUME_M3     = 0.5;    // room volume: 1 m x 1 m x 0.5 m = 0.5 m3
const float MAX_POWER_WATTS    = 48.0;   // rated power of all 5 fan groups at 100 % (W)
const float GRID_CO2_G_PER_KWH = 450.0;  // grid emission factor (g CO2 per kWh)
const float GRADE_B_MIN_ACH    = 40.0;   // below this ACH the HMI shows "LOW!" (Grade B warning)

// ---- 3b. Heat recovery (fresh air through the Cu plate core) ----
// HR_OUTDOOR_FROM_FRESH_AIR : T outdoor = FRESH AIR ZONE reading; effectiveness and exhaust = design (default)
//                             summer / winter is automatic: fresh air above the exhaust = pre-cooling
// HR_DESIGN_OUTDOOR         : T outdoor = design value below (no sensors needed)
// HR_BOTH_MEASURED          : dT = AFTER RECOVERY UNIT - FRESH AIR ZONE (both LM35DZ readings)
const HrMode HR_MODE = HR_OUTDOOR_FROM_FRESH_AIR;
// Used by HR_DESIGN_OUTDOOR, and as the fallback while FRESH AIR ZONE shows an error (marked * on the LCD)
const bool  HR_SEASON_SUMMER     = true;    // true = summer (pre-cooling), false = winter (pre-heating)
// Design values from the project's engineering calculation (Cu crossflow plate core):
const float HR_EFFECTIVENESS          = 0.60;   // Cu core effectiveness (epsilon)
const float HR_DESIGN_EXHAUST_C       = 22.0;   // room / exhaust air going into the core
const float HR_DESIGN_OUTDOOR_SUMMER_C = 35.0;  // summer design fresh air
const float HR_DESIGN_OUTDOOR_WINTER_C = -2.0;  // winter design fresh air
// What the recovered heat replaces, for the CO2 saved:
const float HR_PLANT_COP_WINTER = 1.0;   // electric pre-heater (COP 1)
const float HR_PLANT_COP_SUMMER = 3.0;   // cooling coil of a typical air-cooled unit (EER about 3)
// Rows of the SENSORS table above (first row = 0). Change these if you re-order the rows.
const uint8_t HR_IN_SENSOR  = 0;         // FRESH AIR ZONE: fresh (outdoor) air before the core
const uint8_t HR_OUT_SENSOR = 1;         // AFTER RECOVERY UNIT: fresh air after it (HR_BOTH_MEASURED only)
const float HR_MIN_DELTA_C  = 0.5;       // smaller temperature changes count as no recovery
// Air properties
const float AIR_DENSITY_KG_M3 = 1.2;     // air density (kg/m3)
const float AIR_CP_J_KGK      = 1005.0;  // specific heat of air (J/kg.K)

// ---- 4. Fan / blower groups (L298N PWM pins) ----
// On an Uno or Nano only pins 3, 5, 6, 9, 10 and 11 give PWM; pins 7 and 8 need a Mega.
const uint8_t NUM_GROUPS = 5;
const uint8_t FAN_PWM_PINS[NUM_GROUPS] = {5, 6, 7, 8, 9};
// false = 12 V group (max PWM 255), true = 5 V group (capped at PWM 170)
const bool FAN_IS_5V[NUM_GROUPS] = {false, false, false, true, true};
const uint8_t MAX_PWM_12V = 255;
const uint8_t MAX_PWM_5V  = 170;

// ---- 5. LCD (HMI) ----
const uint8_t LCD_I2C_ADDRESS = 0x27;
const uint8_t LCD_COLS = 16;
const uint8_t LCD_ROWS = 2;
const unsigned long DISPLAY_INTERVAL_MS = 3000;  // how long each screen stays on
const unsigned long NAME_SCROLL_STEP_MS = 350;   // scroll speed for names longer than the LCD

// =====================================================================
//                          END OF USER INPUTS
// =====================================================================

const uint8_t NUM_SENSORS = sizeof(SENSORS) / sizeof(SENSORS[0]);
// one per sensor, then ventilation, energy, CO2, 2 x heat recovery (+ the Peltier when simulating)
const uint8_t NUM_SCREENS = NUM_SENSORS + 5 + (SIMULATE_SENSORS ? 1 : 0);
static_assert(HR_IN_SENSOR < NUM_SENSORS && HR_OUT_SENSOR < NUM_SENSORS,
              "HR_IN_SENSOR and HR_OUT_SENSOR must be rows of the SENSORS table");
static_assert(LM35_SAMPLES >= 4 && LM35_SAMPLES <= 64, "LM35_SAMPLES must be 4 to 64");
static_assert(READ_FAILS_BEFORE_ERROR >= 1, "READ_FAILS_BEFORE_ERROR must be 1 or more");
static_assert(SIM_AHU_SENSOR < NUM_SENSORS && SIM_ROOM_SENSOR < NUM_SENSORS,
              "SIM_AHU_SENSOR and SIM_ROOM_SENSOR must be rows of the SENSORS table");

LiquidCrystal_I2C lcd(LCD_I2C_ADDRESS, LCD_COLS, LCD_ROWS);

// --- System State & Metrics ---
uint8_t currentFanPercent = 100;
float currentACH          = 0.0;
float currentWatts        = MAX_POWER_WATTS;
float savingPercent       = 0.0;
float energySavedWh       = 0.0;
float co2FootprintGrams   = 0.0;
float co2SavedGrams       = 0.0;

// --- Heat Recovery State ---
bool  hrValid             = false;  // both recovery sensors give a temperature
float hrDeltaC            = 0.0;    // T after recovery unit - T fresh air (+ = pre-heating, - = pre-cooling)
float hrWatts             = 0.0;    // heat recovered now (W)
float hrRecoveredWh       = 0.0;    // heat recovered since start-up (Wh)
float hrCo2SavedGrams     = 0.0;    // CO2 avoided by the recovered heat (g)
float hrOutdoorC          = 0.0;    // outdoor temperature used for the recovery
bool  hrUsingFallback     = false;  // FRESH AIR ZONE has an error, so the design outdoor is used

// --- Sensor Readings ---
float   sensorTempC[NUM_SENSORS];
float   sensorHumRH[NUM_SENSORS];       // DHT sensors only
float   sensorMilliVolts[NUM_SENSORS];  // LM35DZ only: voltage of the latest read
bool    sensorOk[NUM_SENSORS];          // a value is shown on the HMI
bool    sensorLastReadOk[NUM_SENSORS];  // the latest read itself was good
bool    sensorHasValue[NUM_SENSORS];    // at least one good read since start-up
uint8_t sensorFailCount[NUM_SENSORS];   // bad reads in a row

// --- Simulated Process (SIMULATE_SENSORS) ---
float simFreshC, simAfterRecoveryC, simAhuC, simRoomC;  // simulated temperatures (degC)
float simAhuSetC;                    // where the Peltier holds the air, inside SIM_AHU_MIN_C..MAX_C
float simAhuRH, simRoomRH;
bool  simPeltierOn = false;
bool  simPeltierAuto = true;         // still waiting for the automatic switch-on
unsigned long simStartMs = 0;
unsigned long simLastMs = 0;
unsigned long simRampStartMs = 0;    // when the Peltier last switched
float simRampFromC = 0.0;            // air after the AHU at that moment

// --- Non-Blocking Screen Rotation ---
unsigned long lastSwitchTime = 0;
unsigned long lastMetricTime = 0;
uint8_t screenIndex = 0;  // 0..NUM_SENSORS-1: sensors, then ventilation, energy, CO2
uint8_t nameScrollPos = 0;         // first character of the name shown on the LCD
unsigned long lastScrollTime = 0;

// --- Edge-Synchronized Handshake Helper ---
bool waitForLevel(uint8_t pin, uint8_t level, unsigned int timeoutUs) {
  unsigned long start = micros();
  while (digitalRead(pin) != level) {
    if (micros() - start > timeoutUs) return false;
  }
  return true;
}

// --- Unified DHT11 / DHT22 Sensor Reader ---
bool readDHTSensor(uint8_t pin, bool isTrueDHT22, float &tempC, float &humidity) {
  uint8_t data[5] = {0, 0, 0, 0, 0};

  pinMode(pin, OUTPUT);
  digitalWrite(pin, LOW);
  if (isTrueDHT22) {
    delayMicroseconds(1500);
  } else {
    delay(20);
  }
  digitalWrite(pin, HIGH);
  delayMicroseconds(30);
  pinMode(pin, INPUT_PULLUP);

  if (!waitForLevel(pin, LOW, 150)) return false;
  if (!waitForLevel(pin, HIGH, 150)) return false;
  if (!waitForLevel(pin, LOW, 150)) return false;

  for (int i = 0; i < 40; i++) {
    if (!waitForLevel(pin, HIGH, 100)) return false;
    unsigned long highStart = micros();
    if (!waitForLevel(pin, LOW, 120)) return false;
    unsigned long highDuration = micros() - highStart;

    data[i / 8] <<= 1;
    if (highDuration > 45) data[i / 8] |= 1;
  }

  if (((data[0] + data[1] + data[2] + data[3]) & 0xFF) != data[4]) return false;

  if (isTrueDHT22) {
    humidity = ((data[0] << 8) | data[1]) * 0.1;
    int16_t rawTemp = ((data[2] & 0x7F) << 8) | data[3];
    tempC = rawTemp * 0.1;
    if (data[2] & 0x80) tempC = -tempC;
  } else {
    humidity = data[0] + (data[1] * 0.1);
    tempC = data[2] + (data[3] * 0.1);
  }

  return true;
}

// --- LM35DZ Reader: datasheet scale, trimmed mean of LM35_SAMPLES readings ---
// Sorting the readings and dropping the lowest and highest quarter removes
// spikes from fan switching before averaging.
bool readLM35(uint8_t pin, float &tempC, float &milliVolts) {
  uint16_t samples[LM35_SAMPLES];
  analogRead(pin);  // discard the first reading after the ADC switches channel
  for (uint8_t n = 0; n < LM35_SAMPLES; n++) {
    samples[n] = analogRead(pin);
    delayMicroseconds(LM35_SAMPLE_GAP_US);
  }
  for (uint8_t a = 1; a < LM35_SAMPLES; a++) {  // insertion sort, smallest first
    uint16_t v = samples[a];
    int8_t b = a - 1;
    while (b >= 0 && samples[b] > v) {
      samples[b + 1] = samples[b];
      b--;
    }
    samples[b + 1] = v;
  }
  const uint8_t trim = LM35_SAMPLES / 4;
  uint32_t sum = 0;
  for (uint8_t n = trim; n < LM35_SAMPLES - trim; n++) {
    sum += samples[n];
  }
  float counts = sum / (float)(LM35_SAMPLES - 2 * trim);
  milliVolts = counts * LM35_ADC_REF_VOLTS * 1000.0 / 1024.0;
  tempC = (milliVolts - LM35_ZERO_MV) / LM35_MV_PER_C;
  return tempC >= LM35_MIN_VALID_C && tempC <= LM35_MAX_VALID_C;
}

// --- Simulated Process (SIMULATE_SENSORS) ---
float simRandom(float size) {  // random number from -size to +size
  return random(-1000, 1001) * size / 1000.0;
}

// Moves a value by a small random step and keeps it inside lo..hi
float simWalk(float value, float step, float lo, float hi) {
  value += simRandom(step);
  if (value > hi) value = 2 * hi - value;  // bounce back from the edge
  if (value < lo) value = 2 * lo - value;
  if (value > hi) value = hi;
  if (value < lo) value = lo;
  return value;
}

float simAfterCore(float freshC, float roomC) {  // Cu core, epsilon-NTU
  return freshC - HR_EFFECTIVENESS * (freshC - roomC);
}

void simSetPeltier(bool on, unsigned long now) {
  if (on == simPeltierOn) return;
  simPeltierOn = on;
  simRampStartMs = now;
  simRampFromC = simAhuC;
  Serial.print(F("Peltier "));
  Serial.print(on ? F("ON: the air after the AHU cools to ") : F("OFF: the air after the AHU warms up again in "));
  if (on) {
    Serial.print(SIM_AHU_MIN_C, 0);
    Serial.print(F("-"));
    Serial.print(SIM_AHU_MAX_C, 0);
    Serial.print(F(" C in "));
  }
  Serial.print(SIM_PELTIER_COOL_S);
  Serial.println(F(" s"));
}

void simStart(unsigned long now) {
  randomSeed(micros() + analogRead(SENSORS[HR_IN_SENSOR].pin) * 31UL + analogRead(SENSORS[HR_OUT_SENSOR].pin));
  simFreshC = SIM_FRESH_MIN_C + random(0, 1001) * (SIM_FRESH_MAX_C - SIM_FRESH_MIN_C) / 1000.0;
  simRoomC = SIM_ROOM_START_C;
  simAfterRecoveryC = simAfterCore(simFreshC, simRoomC);
  simAhuC = simAfterRecoveryC + SIM_FAN_HEAT_C;
  simAhuSetC = (SIM_AHU_MIN_C + SIM_AHU_MAX_C) / 2;
  simAhuRH = SIM_AHU_RH;
  simRoomRH = SIM_ROOM_RH;
  simStartMs = now;
  simLastMs = now;
}

// Moves the whole process forward to 'now'
void simUpdate(unsigned long now) {
  float dt = (now - simLastMs) / 1000.0;  // seconds since the last update
  simLastMs = now;
  if (simPeltierAuto && now - simStartMs >= SIM_PELTIER_ON_AT_S * 1000UL) {
    simPeltierAuto = false;
    simSetPeltier(true, now);
  }

  // Outdoor air and the Cu core
  simFreshC = simWalk(simFreshC, SIM_STEP_C, SIM_FRESH_MIN_C, SIM_FRESH_MAX_C);
  simAfterRecoveryC = simAfterCore(simFreshC, simRoomC) + simRandom(0.2);

  // AHU: Peltier on = held in the set range, off = fresh air after the core plus fan heat.
  // After each switch the air moves there in a straight line over SIM_PELTIER_COOL_S.
  simAhuSetC = simWalk(simAhuSetC, SIM_STEP_C / 2, SIM_AHU_MIN_C, SIM_AHU_MAX_C);
  float target = simPeltierOn ? simAhuSetC : simAfterRecoveryC + SIM_FAN_HEAT_C;
  float done = (now - simRampStartMs) / (SIM_PELTIER_COOL_S * 1000.0);
  if (simRampStartMs == 0 || done >= 1.0) {
    simAhuC = target;
  } else {
    simAhuC = simRampFromC + (target - simRampFromC) * done;
  }

  // Room: follows the supply air slowly, a little warmer from its own heat gains
  float roomTarget = simAhuC + SIM_ROOM_ABOVE_SUPPLY_C;
  float k = dt / SIM_ROOM_LAG_S;
  if (k > 1.0) k = 1.0;
  simRoomC += (roomTarget - simRoomC) * k + simRandom(0.05);

  simAhuRH = simWalk(simAhuRH, SIM_STEP_RH, SIM_AHU_RH - SIM_RH_SPAN, SIM_AHU_RH + SIM_RH_SPAN);
  simRoomRH = simWalk(simRoomRH, SIM_STEP_RH, SIM_ROOM_RH - SIM_RH_SPAN, SIM_ROOM_RH + SIM_RH_SPAN);
}

// Seconds until the air after the AHU reaches where the Peltier is taking it (0 = there)
unsigned long simPeltierSecondsLeft(unsigned long now) {
  if (simRampStartMs == 0) return 0;
  unsigned long gone = (now - simRampStartMs) / 1000UL;
  return gone >= SIM_PELTIER_COOL_S ? 0 : SIM_PELTIER_COOL_S - gone;
}

bool simulateSensor(uint8_t i, float &tempC, float &humidity) {
  humidity = 0;
  if (i == HR_IN_SENSOR)         tempC = simFreshC;
  else if (i == HR_OUT_SENSOR)   tempC = simAfterRecoveryC;
  else if (i == SIM_AHU_SENSOR)  { tempC = simAhuC;  humidity = simAhuRH; }
  else if (i == SIM_ROOM_SENSOR) { tempC = simRoomC; humidity = simRoomRH; }
  else                           tempC = simRoomC;
  return true;
}

// --- Read One Sensor From the Table ---
void readSensor(uint8_t i) {
  const SensorConfig &s = SENSORS[i];
  float t = 0, h = 0;
  bool ok;
  if (SIMULATE_SENSORS) {
    ok = simulateSensor(i, t, h);
    sensorMilliVolts[i] = LM35_ZERO_MV + t * LM35_MV_PER_C;  // the voltage a real LM35 would give
  } else if (s.type == LM35DZ_SENSOR) {
    ok = readLM35(s.pin, t, sensorMilliVolts[i]);
  } else {
    ok = readDHTSensor(s.pin, s.type == DHT22_SENSOR, t, h);
  }
  sensorLastReadOk[i] = ok;
  if (ok) {
    sensorTempC[i] = t + s.offsetC;
    sensorHumRH[i] = h;
    sensorHasValue[i] = true;
    sensorFailCount[i] = 0;
  } else if (sensorFailCount[i] < 255) {
    sensorFailCount[i]++;
  }
  // Keep showing the last good value until READ_FAILS_BEFORE_ERROR bad reads in a row
  sensorOk[i] = sensorHasValue[i] && sensorFailCount[i] < READ_FAILS_BEFORE_ERROR;
}

// --- Safe Fan Speed Control (0% to 100%) ---
void setGroupSpeedPercent(uint8_t groupIndex, uint8_t percent) {
  if (groupIndex >= NUM_GROUPS) return;
  if (percent > 100) percent = 100;

  uint8_t maxAllowed = FAN_IS_5V[groupIndex] ? MAX_PWM_5V : MAX_PWM_12V;
  uint8_t pwmValue = map(percent, 0, 100, 0, maxAllowed);
  analogWrite(FAN_PWM_PINS[groupIndex], pwmValue);
}

void setAllFansPercent(uint8_t percent) {
  if (percent > 100) percent = 100;
  currentFanPercent = percent;
  for (uint8_t i = 0; i < NUM_GROUPS; i++) {
    setGroupSpeedPercent(i, percent);
  }
}

// --- Compute ACH, Energy Saving, and Carbon Footprint ---
void updateHVACMetrics(unsigned long now) {
  float elapsedHours = (now - lastMetricTime) / 3600000.0;
  lastMetricTime = now;

  float speedRatio = currentFanPercent / 100.0;

  // 1. Air Changes per Hour: ACH = (Q_current * 60) / Room_Volume
  float currentAirflow = MAX_AIRFLOW_M3_MIN * speedRatio;
  currentACH = (currentAirflow * 60.0) / ROOM_VOLUME_M3;

  // 2. Energy Saving via Fan Affinity Law: P_current = P_max * (Speed_Ratio)^3
  currentWatts = MAX_POWER_WATTS * speedRatio * speedRatio * speedRatio;
  float savedWatts = MAX_POWER_WATTS - currentWatts;
  savingPercent = (1.0 - (speedRatio * speedRatio * speedRatio)) * 100.0;

  float usedWh = currentWatts * elapsedHours;
  energySavedWh += savedWatts * elapsedHours;

  // 3. Carbon Footprint & CO2 Saved: grams = kWh * Emission_Factor
  co2FootprintGrams += (usedWh / 1000.0) * GRID_CO2_G_PER_KWH;
  co2SavedGrams = (energySavedWh / 1000.0) * GRID_CO2_G_PER_KWH;

  // 4. Heat Recovery: Q = rho x V x cp x |dT|, with V the fresh airflow through the core
  float capacityWperK = AIR_DENSITY_KG_M3 * (currentAirflow / 60.0) * AIR_CP_J_KGK;  // m3/min -> W/K
  hrDeltaC = 0.0;
  hrWatts = 0.0;
  hrUsingFallback = false;
  if (HR_MODE == HR_BOTH_MEASURED) {
    hrValid = sensorOk[HR_IN_SENSOR] && sensorOk[HR_OUT_SENSOR];
    if (hrValid) {
      hrOutdoorC = sensorTempC[HR_IN_SENSOR];
      hrDeltaC = sensorTempC[HR_OUT_SENSOR] - sensorTempC[HR_IN_SENSOR];
    }
  } else {
    // Outdoor temperature: the FRESH AIR ZONE reading, or the design value
    if (HR_MODE == HR_OUTDOOR_FROM_FRESH_AIR && sensorOk[HR_IN_SENSOR]) {
      hrOutdoorC = sensorTempC[HR_IN_SENSOR];
    } else {
      hrOutdoorC = HR_SEASON_SUMMER ? HR_DESIGN_OUTDOOR_SUMMER_C : HR_DESIGN_OUTDOOR_WINTER_C;
      hrUsingFallback = (HR_MODE == HR_OUTDOOR_FROM_FRESH_AIR);
    }
    // epsilon-NTU with balanced flows: T after core = T outdoor + epsilon x (T exhaust - T outdoor)
    hrValid = true;
    hrDeltaC = HR_EFFECTIVENESS * (HR_DESIGN_EXHAUST_C - hrOutdoorC);  // + pre-heating, - pre-cooling
  }
  if (hrValid && fabs(hrDeltaC) >= HR_MIN_DELTA_C) {
    hrWatts = capacityWperK * fabs(hrDeltaC);
  }
  float hrWh = hrWatts * elapsedHours;
  hrRecoveredWh += hrWh;
  // CO2 avoided: the heater / cooling coil would have used (recovered heat / COP) of grid electricity
  float plantCop = (hrDeltaC > 0) ? HR_PLANT_COP_WINTER : HR_PLANT_COP_SUMMER;
  hrCo2SavedGrams += (hrWh / plantCop / 1000.0) * GRID_CO2_G_PER_KWH;
}

// --- Grade B Ventilation Check ---
bool achIsGradeB() {
  return currentACH + 0.05 >= GRADE_B_MIN_ACH;  // 0.05 absorbs float rounding
}

// --- LCD Helpers ---
// Prints text on one LCD line from character 'start', cut and padded to the LCD width
void lcdPrintLine(uint8_t row, const char *text, uint8_t start = 0) {
  lcd.setCursor(0, row);
  text += start;
  for (uint8_t c = 0; c < LCD_COLS; c++) {
    if (*text != '\0') {
      lcd.print(*text++);
    } else {
      lcd.print(' ');
    }
  }
}

// Scrolls a sensor name that is longer than the LCD: a short pause, then one
// character every NAME_SCROLL_STEP_MS until the end of the name is in view
void scrollSensorName(unsigned long now) {
  if (screenIndex >= NUM_SENSORS) return;
  const char *name = SENSORS[screenIndex].name;
  uint8_t len = strlen(name);
  if (len <= LCD_COLS || nameScrollPos >= len - LCD_COLS) return;
  unsigned long wait = (nameScrollPos == 0) ? 2 * NAME_SCROLL_STEP_MS : NAME_SCROLL_STEP_MS;
  if (now - lastScrollTime < wait) return;
  lastScrollTime = now;
  nameScrollPos++;
  lcdPrintLine(0, name, nameScrollPos);
}

// Prints a growing total in 5 characters or fewer, then its unit.
// Switches to the bigger unit at 1000 (Wh -> kWh, g -> kg) so the line never overflows.
void lcdPrintTotal(float value, const __FlashStringHelper *unit, const __FlashStringHelper *bigUnit) {
  bool big = value >= 999.95;
  if (big) value /= 1000.0;
  uint8_t decimals = value < 99.995 ? 2 : (value < 999.95 ? 1 : 0);
  lcd.print(value, decimals);
  lcd.print(big ? bigUnit : unit);
}

// --- Alternating LCD Renderer (one screen per sensor + 3 HVAC screens) ---
void updateLCD() {
  lcd.clear();

  if (screenIndex < NUM_SENSORS) {
    // Sensor screen:  "AFTER AHU"
    //                 "T:24.5°C 45%RH"    (LM35DZ shows temperature only)
    uint8_t i = screenIndex;
    nameScrollPos = 0;
    lastScrollTime = millis();
    lcdPrintLine(0, SENSORS[i].name);
    lcd.setCursor(0, 1);
    if (!sensorOk[i]) {
      if (SENSORS[i].type == LM35DZ_SENSOR) {
        lcd.print(F("Error "));       // shows the voltage A2/A3 really sees
        lcd.print(sensorMilliVolts[i], 0);
        lcd.print(F("mV"));
      } else {
        lcd.print(F("Sensor Error!"));
      }
    } else {
      lcd.print(F("T:"));
      lcd.print(sensorTempC[i], 1);
      lcd.print((char)223);  // degree sign
      lcd.print(F("C"));
      if (SENSORS[i].type != LM35DZ_SENSOR) {
        lcd.print(F(" "));
        lcd.print(sensorHumRH[i], 0);
        lcd.print(F("%RH"));
      }
    }
    if (SIMULATE_SENSORS) {
      lcd.setCursor(LCD_COLS - 1, 1);
      lcd.print(F("*"));  // * = simulated reading
    }
    return;
  }

  switch (screenIndex - NUM_SENSORS) {
    case 0:  // Ventilation:  "ACH:60.0/h Gr.B" (or "ACH:36.0/h LOW!")  /  "Fan:100% P:48.0W"
      lcd.setCursor(0, 0);
      lcd.print(F("ACH:"));
      lcd.print(currentACH, 1);
      lcd.print(F("/h "));
      lcd.print(achIsGradeB() ? F("Gr.B") : F("LOW!"));
      lcd.setCursor(0, 1);
      lcd.print(F("Fan:"));
      lcd.print(currentFanPercent);
      lcd.print(F("% P:"));
      lcd.print(currentWatts, currentWatts < 99.95 ? 1 : 0);
      lcd.print(F("W"));
      break;

    case 1:  // Fan energy:  "Fan saving:66%"  /  "Saved: 12.34Wh"
      lcd.setCursor(0, 0);
      lcd.print(F("Fan saving:"));
      lcd.print(savingPercent, 0);
      lcd.print(F("%"));
      lcd.setCursor(0, 1);
      lcd.print(F("Saved: "));
      lcdPrintTotal(energySavedWh, F("Wh"), F("kWh"));
      break;

    case 2:  // Carbon footprint:  "CO2 emit:12.34g"  /  "CO2 save:5.67g"
      lcd.setCursor(0, 0);
      lcd.print(F("CO2 emit:"));
      lcdPrintTotal(co2FootprintGrams, F("g"), F("kg"));
      lcd.setCursor(0, 1);
      lcd.print(F("CO2 save:"));
      lcdPrintTotal(co2SavedGrams, F("g"), F("kg"));
      break;

    case 3:  // Heat recovery now:  "HR: PRE-HEATING"  /  "dT:+4.9C Q:49W"
      lcd.setCursor(0, 0);
      if (!hrValid)            lcd.print(F("HR: SENSOR ERR"));
      else if (hrWatts == 0.0) lcd.print(F("HR: NO RECOVERY"));
      else if (hrDeltaC > 0)   lcd.print(F("HR: PRE-HEATING"));
      else                     lcd.print(F("HR: PRE-COOLING"));
      if (hrUsingFallback) {
        lcd.setCursor(LCD_COLS - 1, 0);
        lcd.print(F("*"));  // * = FRESH AIR ZONE error, design outdoor temperature used
      }
      lcd.setCursor(0, 1);
      if (hrValid) {
        lcd.print(F("dT:"));
        if (hrDeltaC >= 0) lcd.print(F("+"));
        lcd.print(hrDeltaC, fabs(hrDeltaC) < 9.95 ? 1 : 0);  // whole degrees from 10 degC, to fit 16 characters
        lcd.print((char)223);  // degree sign
        lcd.print(F("C Q:"));
        lcd.print(hrWatts, 0);
        lcd.print(F("W"));
      } else {
        lcd.print(F("check LM35s"));
      }
      break;

    case 4:  // Heat recovery totals:  "HR save:49.07Wh"  /  "HR CO2:22.08g"
      lcd.setCursor(0, 0);
      lcd.print(F("HR save:"));
      lcdPrintTotal(hrRecoveredWh, F("Wh"), F("kWh"));
      lcd.setCursor(0, 1);
      lcd.print(F("HR CO2:"));
      lcdPrintTotal(hrCo2SavedGrams, F("g"), F("kg"));
      break;

    case 5: {  // Simulated AHU Peltier:  "AHU PELTIER: ON"  /  "Cooling: 42 s" or "Air at 20.6°C"
      unsigned long now = millis();
      unsigned long left = simPeltierSecondsLeft(now);
      lcd.setCursor(0, 0);
      lcd.print(simPeltierOn ? F("AHU PELTIER: ON") : F("AHU PELTIER: OFF"));
      lcd.setCursor(0, 1);
      if (simPeltierOn && left > 0) {
        lcd.print(F("Cooling: "));
        lcd.print(left);
        lcd.print(F(" s"));
      } else if (simPeltierOn) {
        lcd.print(F("Air at "));
        lcd.print(simAhuC, 1);
        lcd.print((char)223);  // degree sign
        lcd.print(F("C"));
      } else if (simPeltierAuto) {
        unsigned long gone = (now - simStartMs) / 1000UL;
        lcd.print(F("Starts in "));
        lcd.print(gone >= SIM_PELTIER_ON_AT_S ? 0 : SIM_PELTIER_ON_AT_S - gone);
        lcd.print(F(" s"));
      } else {
        lcd.print(F("Off (p = on)"));
      }
      break;
    }
  }
}

// --- Serial Monitor Telemetry (same names as the LCD) ---
void printTelemetry() {
  if (SIMULATE_SENSORS) {
    Serial.print(F("SIMULATED | Peltier "));
    Serial.print(simPeltierOn ? F("ON") : F("OFF"));
    unsigned long left = simPeltierSecondsLeft(millis());
    if (left > 0) {
      Serial.print(simPeltierOn ? F(" cooling, ") : F(" warming, "));
      Serial.print(left);
      Serial.print(F(" s left"));
    }
    Serial.print(F(" | "));
  }
  for (uint8_t i = 0; i < NUM_SENSORS; i++) {
    Serial.print(SENSORS[i].name);
    Serial.print(F(": "));
    if (!sensorOk[i]) {
      Serial.print(F("Err"));
    } else {
      Serial.print(sensorTempC[i], 1);
      Serial.print(F("C"));
      if (SENSORS[i].type != LM35DZ_SENSOR) {
        Serial.print(F(" "));
        Serial.print(sensorHumRH[i], 0);
        Serial.print(F("%RH"));
      }
    }
    if (SENSORS[i].type == LM35DZ_SENSOR) {
      Serial.print(F(" ("));
      Serial.print(sensorMilliVolts[i], 0);
      Serial.print(F("mV)"));
    }
    if (!sensorLastReadOk[i]) {
      Serial.print(F(" [bad read "));
      Serial.print(sensorFailCount[i]);
      Serial.print(F("]"));
    }
    Serial.print(F(" | "));
  }
  Serial.print(F("Fan:"));
  Serial.print(currentFanPercent);
  Serial.print(F("% | ACH:"));
  Serial.print(currentACH, 1);
  if (!achIsGradeB()) Serial.print(F(" (BELOW GRADE B)"));
  Serial.print(F(" | P:"));
  Serial.print(currentWatts, 1);
  Serial.print(F("W | Saving:"));
  Serial.print(savingPercent, 0);
  Serial.print(F("% ("));
  Serial.print(energySavedWh, 2);
  Serial.print(F("Wh) | CO2 emit:"));
  Serial.print(co2FootprintGrams, 2);
  Serial.print(F("g save:"));
  Serial.print(co2SavedGrams, 2);
  Serial.print(F("g | HR:"));
  if (!hrValid) {
    Serial.print(F(" sensor error"));
  } else {
    Serial.print(F(" outdoor "));
    Serial.print(hrOutdoorC, 1);
    if (HR_MODE == HR_DESIGN_OUTDOOR || hrUsingFallback) {
      Serial.print(F("C (design"));
      if (hrUsingFallback) Serial.print(F(", FRESH AIR ZONE error"));
      Serial.print(F(")"));
    } else {
      Serial.print(F("C (FRESH AIR ZONE)"));
    }
    Serial.print(F(" dT:"));
    if (hrDeltaC >= 0) Serial.print(F("+"));
    Serial.print(hrDeltaC, 1);
    Serial.print(F("C Q:"));
    Serial.print(hrWatts, 1);
    Serial.print(F("W"));
  }
  Serial.print(F(" saved:"));
  Serial.print(hrRecoveredWh, 2);
  Serial.print(F("Wh CO2:"));
  Serial.print(hrCo2SavedGrams, 2);
  Serial.println(F("g"));
}

// --- Print the User Inputs (at start-up and on the 'i' command) ---
void printUserInputs() {
  Serial.println(F("=== HRAP user inputs ==="));
  if (SIMULATE_SENSORS) {
    Serial.print(F("SIMULATED PROCESS (SIMULATE_SENSORS = true), marked * on the LCD: Peltier on at "));
    Serial.print(SIM_PELTIER_ON_AT_S);
    Serial.print(F(" s, air after the AHU cools in "));
    Serial.print(SIM_PELTIER_COOL_S);
    Serial.println(F(" s; p = Peltier on / off"));
  }
  for (uint8_t i = 0; i < NUM_SENSORS; i++) {
    const SensorConfig &s = SENSORS[i];
    Serial.print(F("Sensor "));
    Serial.print(i + 1);
    Serial.print(F(": "));
    Serial.print(s.name);
    Serial.print(F(" | pin "));
    if (s.pin >= A0) {
      Serial.print(F("A"));
      Serial.print(s.pin - A0);
    } else {
      Serial.print(s.pin);
    }
    Serial.print(F(" | "));
    if (s.type == LM35DZ_SENSOR)     Serial.print(F("LM35DZ"));
    else if (s.type == DHT22_SENSOR) Serial.print(F("DHT22"));
    else                             Serial.print(F("DHT11"));
    Serial.print(F(" | offset "));
    Serial.print(s.offsetC, 1);
    Serial.println(F(" C"));
  }
  Serial.print(F("LM35 ADC reference: "));
  Serial.print(LM35_ADC_REF_VOLTS, 2);
  Serial.println(F(" V"));
  Serial.print(F("Max airflow: "));
  Serial.print(MAX_AIRFLOW_M3_MIN, 2);
  Serial.print(F(" m3/min | Grade B min: "));
  Serial.print(GRADE_B_MIN_ACH, 0);
  Serial.print(F(" ACH | Room volume: "));
  Serial.print(ROOM_VOLUME_M3, 2);
  Serial.println(F(" m3"));
  Serial.print(F("Max fan power: "));
  Serial.print(MAX_POWER_WATTS, 1);
  Serial.print(F(" W | Grid CO2: "));
  Serial.print(GRID_CO2_G_PER_KWH, 0);
  Serial.println(F(" g/kWh"));
  Serial.print(F("Heat recovery: "));
  if (HR_MODE != HR_BOTH_MEASURED) {
    if (HR_MODE == HR_OUTDOOR_FROM_FRESH_AIR) {
      Serial.print(F("outdoor = "));
      Serial.print(SENSORS[HR_IN_SENSOR].name);
      Serial.print(F(" (if error: "));
    } else {
      Serial.print(F("outdoor = design ("));
    }
    Serial.print(HR_SEASON_SUMMER ? F("summer ") : F("winter "));
    Serial.print(HR_SEASON_SUMMER ? HR_DESIGN_OUTDOOR_SUMMER_C : HR_DESIGN_OUTDOOR_WINTER_C, 1);
    Serial.print(F(" C), exhaust "));
    Serial.print(HR_DESIGN_EXHAUST_C, 1);
    Serial.print(F(" C, effectiveness "));
    Serial.print(HR_EFFECTIVENESS, 2);
  } else {
    Serial.print(F("measured, "));
    Serial.print(SENSORS[HR_IN_SENSOR].name);
    Serial.print(F(" -> "));
    Serial.print(SENSORS[HR_OUT_SENSOR].name);
  }
  Serial.print(F(" | plant COP winter "));
  Serial.print(HR_PLANT_COP_WINTER, 1);
  Serial.print(F(" / summer "));
  Serial.println(HR_PLANT_COP_SUMMER, 1);
  Serial.println(F("Commands: 0-9 = fans 0-90 %, f = 100 %, i = show these inputs, p = Peltier (simulation)"));
}

// --- Fan Speed Command From the Serial Monitor ---
void applyFanCommand(uint8_t pct) {
  updateHVACMetrics(millis());  // accumulate energy at the old speed first
  setAllFansPercent(pct);
  updateHVACMetrics(millis());

  // Jump to the ventilation screen so the new ACH and its Grade B status are seen
  screenIndex = NUM_SENSORS;
  lastSwitchTime = millis();
  updateLCD();

  Serial.print(F("All fan groups set to "));
  Serial.print(pct);
  Serial.print(F("% -> ACH "));
  Serial.print(currentACH, 1);
  Serial.println(F(" /h"));
  if (!achIsGradeB()) {
    Serial.print(F("WARNING: ACH is below Grade B (min "));
    Serial.print(GRADE_B_MIN_ACH, 0);
    Serial.println(F(" /h). Raise the fan speed."));
  }
}

void setup() {
  Serial.begin(115200);

  for (uint8_t i = 0; i < NUM_GROUPS; i++) {
    pinMode(FAN_PWM_PINS[i], OUTPUT);
  }
  setAllFansPercent(100);

  lcd.init();
  lcd.backlight();
  lcd.setCursor(0, 0);
  lcd.print(F("HRAP Online"));
  lcd.setCursor(0, 1);
  lcd.print(F("Fans: 100% Safe"));

  printUserInputs();
  delay(2000);

  if (SIMULATE_SENSORS) {
    simStart(millis());
    simUpdate(millis());
  }
  for (uint8_t i = 0; i < NUM_SENSORS; i++) {
    readSensor(i);
  }

  lastMetricTime = millis();
  updateHVACMetrics(lastMetricTime);
  updateLCD();
  lastSwitchTime = lastMetricTime;
}

void loop() {
  // Non-blocking Serial commands: '0'-'9' = 0 %-90 %, 'f' = 100 %, 'i' = user inputs, 'p' = Peltier
  if (Serial.available() > 0) {
    char cmd = Serial.read();
    if (cmd >= '0' && cmd <= '9') {
      applyFanCommand((cmd - '0') * 10);
    } else if (cmd == 'f' || cmd == 'F') {
      applyFanCommand(100);
    } else if (cmd == 'i' || cmd == 'I') {
      printUserInputs();
    } else if ((cmd == 'p' || cmd == 'P') && SIMULATE_SENSORS) {
      simPeltierAuto = false;
      simUpdate(millis());
      simSetPeltier(!simPeltierOn, millis());
    }
  }

  // Next LCD screen every DISPLAY_INTERVAL_MS
  unsigned long now = millis();
  if (now - lastSwitchTime >= DISPLAY_INTERVAL_MS) {
    lastSwitchTime = now;
    screenIndex = (screenIndex + 1) % NUM_SCREENS;
    if (SIMULATE_SENSORS) simUpdate(now);

    // LM35DZ: a quick analog read, so refresh both every time.
    // DHT: slow and needs 1-2 s between reads, so read it just before its own screen.
    for (uint8_t i = 0; i < NUM_SENSORS; i++) {
      if (SENSORS[i].type == LM35DZ_SENSOR || i == screenIndex) {
        readSensor(i);
      }
    }

    updateHVACMetrics(now);
    updateLCD();
    printTelemetry();
  }

  // Long sensor names scroll along the top line
  scrollSensorName(millis());
}
