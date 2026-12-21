#include <Wire.h>
#include <LiquidCrystal_I2C.h>

// =====================================================
// HRAP - SIMULATION MODE
// 5 FAN GROUPS + 4 TEMPERATURE SENSORS + 16x2 LCD
//
// The LCD shows only "HRAP ONLINE".
// Readings and calculations go to the Serial Monitor (115200 baud).
// =====================================================

LiquidCrystal_I2C lcd(0x27, 16, 2);

// ================= FAN SETTINGS =================

const byte NUM_GROUPS = 5;

const byte FAN_PWM_PINS[NUM_GROUPS] = {
  5, 6, 7, 8, 9
};

const bool FAN_IS_5V[NUM_GROUPS] = {
  false, false, false, true, true
};

const byte MAX_PWM_12V = 255;
const byte MAX_PWM_5V = 170;

int currentFanPercent = 100;

// ================= SENSOR SETTINGS =================

const byte NUM_SENSORS = 4;

const char* sensorNames[NUM_SENSORS] = {
  "FRESH AIR ZONE",
  "AFTER RECOVERY UNIT",
  "AFTER AHU",
  "THE VIAL FILLING ROOM"
};

// Temperatures in tenths of a degree

const int baseTemp[NUM_SENSORS] = {
  195, 178, 162, 147
};

float sensorTempC[NUM_SENSORS] = {
  19.5, 17.8, 16.2, 14.7
};

int sensorHumidity[NUM_SENSORS] = {
  0, 0, 46, 50
};

float sensorMilliVolts[NUM_SENSORS] = {
  195, 178, 0, 0
};

// ================= SIMULATION SETTINGS =================

const int MAX_TEMP = 200;  // 20.0 C
const int MIN_TEMP = 100;  // 10.0 C
const int MIN_GAP = 4;     // 0.4 C

int commonDrift = 0;
int targetDrift = 0;

int localVariation[NUM_SENSORS] = {
  0, 0, 0, 0
};

int outlier[NUM_SENSORS] = {
  0, 0, 0, 0
};

int driftCountdown = 0;
int outlierCountdown = 12;

// ================= HVAC SETTINGS =================

const float MAX_AIRFLOW_M3_MIN = 0.5;
const float ROOM_VOLUME_M3 = 0.5;
const float MAX_POWER_WATTS = 48.0;

const float GRID_CO2_G_PER_KWH = 450.0;
const float GRADE_B_MIN_ACH = 40.0;

const float AIR_DENSITY = 1.2;
const float AIR_CP = 1005.0;

const float COOLING_COP = 3.0;
const float HEATING_COP = 1.0;

// ================= HVAC VARIABLES =================

float currentACH = 0.0;
float currentWatts = 0.0;

float savingPercent = 0.0;
float energySavedWh = 0.0;

float co2FootprintGrams = 0.0;
float co2SavedGrams = 0.0;

float hrDeltaC = 0.0;
float hrWatts = 0.0;

float hrRecoveredWh = 0.0;
float hrCo2SavedGrams = 0.0;

// ================= TIMING =================

const unsigned long UPDATE_INTERVAL = 3000;

unsigned long lastUpdate = 0;
unsigned long lastMetricTime = 0;

// =====================================================
// LCD: SHOWS ONLY "HRAP ONLINE"
// =====================================================

void showHrapOnline() {

  lcd.clear();

  // Centred on the top line: (16 - 11 characters) / 2 = 2

  lcd.setCursor(2, 0);

  lcd.print(F("HRAP ONLINE"));
}

// =====================================================
// SIMULATED SENSOR READINGS
// =====================================================

void simulateReadings() {

  // Gradual environmental temperature changes

  if (driftCountdown <= 0) {
    targetDrift = random(-8, 6);
    driftCountdown = random(8, 25);
  }

  driftCountdown--;

  if (commonDrift < targetDrift) {
    commonDrift++;
  }
  else if (commonDrift > targetDrift) {
    commonDrift--;
  }

  // Occasional outliers every 24-75 seconds

  outlierCountdown--;

  if (outlierCountdown <= 0) {

    int selectedSensor = random(0, NUM_SENSORS);

    int magnitude = random(5, 11);

    if (random(0, 2) == 0) {
      magnitude = -magnitude;
    }

    outlier[selectedSensor] = magnitude;

    outlierCountdown = random(8, 26);
  }

  int readings[NUM_SENSORS];

  for (int i = 0; i < NUM_SENSORS; i++) {

    // Independent temperature fluctuations

    localVariation[i] += random(-2, 3);
    localVariation[i] = constrain(localVariation[i], -5, 5);

    // Additional sensor noise

    int noise = random(-2, 3);

    int temperature =
      baseTemp[i]
      + commonDrift
      + localVariation[i]
      + noise
      + outlier[i];

    // Limit temperature to 20 degrees

    readings[i] = constrain(temperature, MIN_TEMP, MAX_TEMP);

    // Gradual recovery from outliers

    if (outlier[i] > 0) {
      outlier[i] -= min(outlier[i], 3);
    }
    else if (outlier[i] < 0) {
      outlier[i] += min(-outlier[i], 3);
    }
  }

  // Maintain descending temperature order

  for (int i = 1; i < NUM_SENSORS; i++) {
    if (readings[i] > readings[i - 1] - MIN_GAP) {
      readings[i] = readings[i - 1] - MIN_GAP;
    }
  }

  // Convert to Celsius

  for (int i = 0; i < NUM_SENSORS; i++) {
    sensorTempC[i] = readings[i] / 10.0;
  }

  // Simulated LM35 voltage readings

  sensorMilliVolts[0] = sensorTempC[0] * 10.0;
  sensorMilliVolts[1] = sensorTempC[1] * 10.0;

  // Simulated humidity fluctuations

  if (random(0, 3) == 0) {
    sensorHumidity[2] += random(-2, 3);
  }

  if (random(0, 3) == 0) {
    sensorHumidity[3] += random(-2, 3);
  }

  sensorHumidity[2] = constrain(sensorHumidity[2], 43, 51);
  sensorHumidity[3] = constrain(sensorHumidity[3], 47, 55);
}

// =====================================================
// FAN SPEED CONTROL
// =====================================================

void setAllFansPercent(int percent) {

  percent = constrain(percent, 0, 100);

  currentFanPercent = percent;

  for (int i = 0; i < NUM_GROUPS; i++) {

    int maximumPWM = FAN_IS_5V[i] ? MAX_PWM_5V : MAX_PWM_12V;

    int pwmValue = map(percent, 0, 100, 0, maximumPWM);

    analogWrite(FAN_PWM_PINS[i], pwmValue);
  }
}

// =====================================================
// HVAC CALCULATIONS
// =====================================================

void updateHVACMetrics(unsigned long now) {

  float elapsedHours = (now - lastMetricTime) / 3600000.0;

  lastMetricTime = now;

  float speedRatio = currentFanPercent / 100.0;

  // Current airflow

  float currentAirflow = MAX_AIRFLOW_M3_MIN * speedRatio;

  // Air changes per hour

  currentACH = (currentAirflow * 60.0) / ROOM_VOLUME_M3;

  // Fan affinity law

  currentWatts = MAX_POWER_WATTS * speedRatio * speedRatio * speedRatio;

  // Power savings

  float savedWatts = MAX_POWER_WATTS - currentWatts;

  savingPercent = (savedWatts / MAX_POWER_WATTS) * 100.0;

  // Energy accumulation

  float usedWh = currentWatts * elapsedHours;

  energySavedWh += savedWatts * elapsedHours;

  // Carbon emissions

  co2FootprintGrams += (usedWh / 1000.0) * GRID_CO2_G_PER_KWH;

  co2SavedGrams = (energySavedWh / 1000.0) * GRID_CO2_G_PER_KWH;

  // Heat recovery calculations

  hrDeltaC = sensorTempC[1] - sensorTempC[0];

  float capacityWperK = AIR_DENSITY * (currentAirflow / 60.0) * AIR_CP;

  if (fabs(hrDeltaC) >= 0.5) {
    hrWatts = capacityWperK * fabs(hrDeltaC);
  }
  else {
    hrWatts = 0.0;
  }

  hrRecoveredWh += hrWatts * elapsedHours;

  float plantCOP = (hrDeltaC < 0) ? COOLING_COP : HEATING_COP;

  hrCo2SavedGrams +=
    ((hrWatts * elapsedHours) / plantCOP / 1000.0) * GRID_CO2_G_PER_KWH;
}

// =====================================================
// SERIAL MONITOR TELEMETRY
// =====================================================

void printTelemetry() {

  Serial.print(F("[HRAP] "));

  for (int i = 0; i < NUM_SENSORS; i++) {

    Serial.print(sensorNames[i]);
    Serial.print(F(": "));
    Serial.print(sensorTempC[i], 1);
    Serial.print(F("C"));

    if (i < 2) {
      Serial.print(F(" ("));
      Serial.print(sensorMilliVolts[i], 0);
      Serial.print(F("mV)"));
    }
    else {
      Serial.print(F(" "));
      Serial.print(sensorHumidity[i]);
      Serial.print(F("%RH"));
    }

    Serial.print(F(" | "));
  }

  Serial.print(F("Fan:"));
  Serial.print(currentFanPercent);
  Serial.print(F("% | ACH:"));
  Serial.print(currentACH, 1);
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
  Serial.print(F("g | HR: outdoor "));
  Serial.print(sensorTempC[0], 1);
  Serial.print(F("C (FRESH AIR ZONE) dT:"));

  if (hrDeltaC >= 0) {
    Serial.print(F("+"));
  }

  Serial.print(hrDeltaC, 1);
  Serial.print(F("C Q:"));
  Serial.print(hrWatts, 1);
  Serial.print(F("W saved:"));
  Serial.print(hrRecoveredWh, 2);
  Serial.print(F("Wh CO2:"));
  Serial.print(hrCo2SavedGrams, 2);
  Serial.println(F("g"));
}

// =====================================================
// SYSTEM INFORMATION
// =====================================================

void printSettings() {

  Serial.println();
  Serial.println(F("=============================="));
  Serial.println(F("HRAP Online"));
  Serial.println(F("=============================="));
  Serial.println(F("Maximum temperature: 20.0 C"));
  Serial.println(F("1 - FRESH AIR ZONE: 19.5 C"));
  Serial.println(F("2 - AFTER RECOVERY: 17.8 C"));
  Serial.println(F("3 - AFTER AHU: 16.2 C"));
  Serial.println(F("4 - VIAL ROOM: 14.7 C"));
  Serial.println(F("Update interval: 3 seconds"));
  Serial.println(F("Physical fan outputs active"));
  Serial.println(F("LCD shows: HRAP ONLINE"));
  Serial.println(F("0-9 = Fan speed 0-90%"));
  Serial.println(F("F = Fan speed 100%"));
  Serial.println(F("I = System information"));
  Serial.println(F("=============================="));
  Serial.println();
}

// =====================================================
// FAN SPEED COMMAND FROM THE SERIAL MONITOR
// =====================================================

void applyFanCommand(int percent) {

  unsigned long now = millis();

  updateHVACMetrics(now);  // count the energy at the old speed first

  setAllFansPercent(percent);

  updateHVACMetrics(now);

  printTelemetry();
}

// =====================================================
// SETUP
// =====================================================

void setup() {

  Serial.begin(115200);

  // Randomize simulation on startup

  randomSeed(
    ((unsigned long)analogRead(A2) << 16)
    ^ analogRead(A3)
    ^ micros()
  );

  // Configure fan outputs

  for (int i = 0; i < NUM_GROUPS; i++) {
    pinMode(FAN_PWM_PINS[i], OUTPUT);
  }

  setAllFansPercent(100);

  // Initialize LCD: it shows "HRAP ONLINE" and nothing else

  lcd.init();
  lcd.backlight();
  showHrapOnline();

  printSettings();

  // Initial readings

  simulateReadings();

  lastMetricTime = millis();

  updateHVACMetrics(lastMetricTime);

  printTelemetry();

  lastUpdate = millis();
}

// =====================================================
// MAIN LOOP
// =====================================================

void loop() {

  // Serial fan speed commands

  if (Serial.available() > 0) {

    char command = Serial.read();

    if (command >= '0' && command <= '9') {
      applyFanCommand((command - '0') * 10);
    }
    else if (command == 'f' || command == 'F') {
      applyFanCommand(100);
    }
    else if (command == 'i' || command == 'I') {
      printSettings();
    }
  }

  // Update sensor readings every 3 seconds (Serial Monitor only)

  unsigned long now = millis();

  if (now - lastUpdate >= UPDATE_INTERVAL) {

    lastUpdate = now;

    updateHVACMetrics(now);

    simulateReadings();

    updateHVACMetrics(now);

    printTelemetry();
  }
}
