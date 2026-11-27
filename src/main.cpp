#include <Arduino.h>
#include <Wire.h>
#include <LittleFS.h>  
#include <WiFi.h>
#include <HTTPClient.h>
#include "mbedtls/md.h"
#include <Adafruit_MPU6050.h>
#include <Adafruit_SSD1306.h>
#include <Adafruit_Sensor.h>
#include <WiFiManager.h>
#include <WiFiClientSecure.h> 
#include "config.h"

#define SCREEN_WIDTH 128
#define SCREEN_HEIGHT 64
#define OLED_RESET    -1

Adafruit_SSD1306 display(SCREEN_WIDTH, SCREEN_HEIGHT, &Wire, OLED_RESET);
Adafruit_MPU6050 mpu;

// Hardware and Config
const int SWITCH_PIN = 4;
const char* PILOT_ID = "PILOT-406";
const char* LOG_FILE = "/log.txt";
const char* TEMP_LOG_FILE = "/log_tmp.txt"; 

enum SystemState {
  STATE_CALIBRATING,
  STATE_IDLE,
  STATE_RECORDING,
  STATE_SIGN_OFF
};

SystemState currentState = STATE_CALIBRATING;

// We use unsigned long because later, millis() returns an unsigned long. 
// Debouncing Logic
int lastRawReading = HIGH;
int debouncedButtonState = HIGH;
unsigned long lastDebounceTime = 0;
const unsigned long DEBOUNCE_DELAY = 50;

// Calibration & Logging Timing
const int CALIBRATION_SAMPLES = 50;
int sampleCount = 0;
float accelXSum = 0.0, accelYSum = 0.0, accelZSum = 0.0;
float gyroXSum = 0.0, gyroYSum = 0.0, gyroZSum = 0.0;
float accelXOffset = 0.0, accelYOffset = 0.0, accelZOffset = 0.0;
float gyroXOffset = 0.0, gyroYOffset = 0.0, gyroZOffset = 0.0;

unsigned long lastLogTime = 0;
const unsigned long LOG_INTERVAL = 500;
int recordedEntries = 0;

unsigned long lastRetryTime = 0;
const unsigned long RETRY_INTERVAL = 10000;

String computeFileHMAC256(const char* path) {
  File file = LittleFS.open(path, "r");
  if (!file) return "";

  mbedtls_md_context_t ctx;
  mbedtls_md_type_t md_type = MBEDTLS_MD_SHA256;
  mbedtls_md_init(&ctx);

  mbedtls_md_setup(&ctx, mbedtls_md_info_from_type(md_type), 1);
  mbedtls_md_hmac_starts(&ctx, (const unsigned char*)SECRET_KEY, strlen(SECRET_KEY));

  uint8_t buffer[256];
  while (file.available()) {
    size_t bytesRead = file.read(buffer, sizeof(buffer));
    mbedtls_md_hmac_update(&ctx, buffer, bytesRead);
  }
  file.close();

  uint8_t hmac_result[32];
  mbedtls_md_hmac_finish(&ctx, hmac_result);
  mbedtls_md_free(&ctx);

  char hmacStr[65];
  for (int i = 0; i < 32; i++) {
    sprintf(hmacStr + (i * 2), "%02x", hmac_result[i]);
  }
  hmacStr[64] = '\0';

  return String(hmacStr);
}

int highestBundleNumber() {
  int highestNumber = 0;
  File root = LittleFS.open("/");
  File file = root.openNextFile();
  while (file) {
    String fileName = file.name();
    int namePosition = fileName.indexOf("bundle_");
    if (namePosition >= 0) {
      int bundleNumber = fileName.substring(namePosition + 7).toInt();
      if (bundleNumber > highestNumber) highestNumber = bundleNumber;
    }
    file = root.openNextFile();
  }
  return highestNumber;
}

String oldestPendingBundle() {
  String oldestPath = "";
  File root = LittleFS.open("/");
  File file = root.openNextFile();
  while (file) {
    String filePath = file.name();
    if (filePath.indexOf("bundle_") >= 0) {
      if (!filePath.startsWith("/")) filePath = "/" + filePath;
      if (oldestPath == "" || filePath < oldestPath) oldestPath = filePath;
    }
    file = root.openNextFile();
  }
  return oldestPath;
}

bool createDataBundle(String hmacSig, const String& bundlePath) {
  File logFile = LittleFS.open(LOG_FILE, "r");
  if (!logFile) return false;
  File bundleFile = LittleFS.open(bundlePath, "w");
  if (!bundleFile) {
    logFile.close(); 
    return false;
  }
  bundleFile.println("{");
  bundleFile.printf("  \"pilot_id\": \"%s\",\n", PILOT_ID);
  bundleFile.printf("  \"upload_timestamp\": \"%lu\",\n", millis());
  bundleFile.printf("  \"sha256_signature\": \"%s\",\n", hmacSig.c_str());
  bundleFile.printf("  \"total_entries\": %d,\n", recordedEntries);
  bundleFile.println("  \"telemetry_log\": [");
  bool first = true;
  while (logFile.available()) {
    String line = logFile.readStringUntil('\n');
    if (!first) {
      bundleFile.print(",\n");
    }
    bundleFile.printf("    \"%s\"", line.c_str());
    first = false;
  }
  bundleFile.print("\n");
  bundleFile.println("  ]");
  bundleFile.println("}");

  logFile.close(); 
  bundleFile.close();
  return true;
}

int countEntries(const char* path) {
  File logFile = LittleFS.open(path, "r");
  if (!logFile) return 0; 

  int entries = 0; 

  while(logFile.available()) {
    if (logFile.read() == '\n') {
      entries++;
    }
  }
  logFile.close();
  return entries; 
}

bool repairLog(const char* path, const char* tempPath) {
  File logFile = LittleFS.open(path, "r"); 
  if (!logFile) return false; 
  size_t lastEntry = 0; 

  while (logFile.available()) {
    if (logFile.read() == '\n') {
      lastEntry = logFile.position(); 
    }
  }
  size_t logSize = logFile.size(); 
  logFile.close(); 
  if (lastEntry != logSize) { 
    File logFileO = LittleFS.open(path, "r");
    if (!logFileO) return false; 

    File tempFile = LittleFS.open(tempPath, "w"); 
    if (!tempFile) {
          logFileO.close(); 
          return false;
    }

    while (logFileO.position() < lastEntry) {
      uint8_t currentByte = logFileO.read(); 
      tempFile.write(currentByte); 
    } 
    logFileO.close(); 
    tempFile.close(); 
    LittleFS.remove(path); 
    if (!LittleFS.rename(tempPath, path)) {
      Serial.println("Rename failed, good data is in the temp file");
      return false; 
    }
    Serial.printf("Dropped %u bytes of partial line\n", (unsigned)(logSize - lastEntry));
    return true; 
  } 
    return true; 
}

bool finalizeLog(String& bundlePathOut) {
  if (!repairLog(LOG_FILE, TEMP_LOG_FILE)) return false; 
  recordedEntries = countEntries(LOG_FILE); 
  if (recordedEntries == 0) {
    LittleFS.remove(LOG_FILE);
    Serial.println("Empty session, DESTROYED");
    return false; 
  } 
  String fileHMAC = computeFileHMAC256(LOG_FILE); 
  if (fileHMAC == ""){
    return false; 
  }
  char bundlePath[32];
  snprintf(bundlePath, sizeof(bundlePath), "/bundle_%04d.json", highestBundleNumber() + 1);
  bundlePathOut = bundlePath; 
  bool bundled = createDataBundle(fileHMAC, bundlePathOut);
  if (!bundled) {
    return false; 
  }
  LittleFS.remove(LOG_FILE); 
  return true; 
}

bool postBundle(const String& bundlePath) {
  File bundleFile = LittleFS.open(bundlePath, "r");
  if (!bundleFile) return false;

  WiFiClientSecure client; 
  client.setInsecure(); 

  HTTPClient http;
  http.begin(client, SERVER_URL);
  http.addHeader("Content-Type", "application/json");
  http.setTimeout(15000);

  int httpCode = http.sendRequest("POST", &bundleFile, bundleFile.size());
  String body = http.getString();
  http.end();
  bundleFile.close(); 
  
  bool success = (httpCode == 200 || httpCode == 201);
  if (success) {
    Serial.printf("[UPLOAD] OK, code %d\n", httpCode); 
    LittleFS.remove(bundlePath); 
  } else {
      if (httpCode == 400 || httpCode == 401 || httpCode == 403 || httpCode == 404 || httpCode == 422) {
        String rejectedPath = bundlePath; 
        rejectedPath.replace("bundle_", "rejected_"); 
        if (!LittleFS.rename(bundlePath, rejectedPath)) {
          Serial.printf("[UPLOAD] rename of %s failed, will be retried\n", bundlePath.c_str());
        } else {
          Serial.printf("[UPLOAD] %s rejected (code %d), moved to %s\n", bundlePath.c_str(), httpCode, rejectedPath.c_str());
        }
      }
      Serial.printf("[UPLOAD] failed, code %d (%s)\n", httpCode, HTTPClient::errorToString(httpCode).c_str());
      Serial.printf("[UPLOAD] server said: %s\n", body.c_str());
  }
  return success;
}

bool uploadBundleOverWiFi(const String& bundlePath) {
    if (WiFi.status() != WL_CONNECTED) {
        WiFiManager wm;
        
        wm.setConfigPortalTimeout(180); 

        if (!wm.autoConnect("ESP32-Telemetry-Setup")) {
            Serial.println("Failed to connect or hit portal timeout");
            return false;
        }
    }

    return postBundle(bundlePath);
}

void retryPendingBundles() {
  if (millis() - lastRetryTime < RETRY_INTERVAL) return;
  lastRetryTime = millis();

  String bundlePath = oldestPendingBundle();
  if (bundlePath == "") return;

  if (WiFi.status() != WL_CONNECTED) {
    WiFi.reconnect();
    return;
  }

  display.clearDisplay();
  display.setCursor(0, 0);
  display.println("STATUS: [ RETRY ]");
  display.println("Sending saved data...");
  display.display();

  postBundle(bundlePath);
}

/* Temp test helper: see if the file truncating actually works
void writeTestFile(const char* path, const char* text) {
  File f = LittleFS.open(path, "w");
  if (f) { f.print(text); f.close(); }
}*/

void setup() {
  Serial.begin(115200);
  delay(1500);   
  Wire.begin(21, 22);
  pinMode(SWITCH_PIN, INPUT_PULLUP);

  if (!display.begin(SSD1306_SWITCHCAPVCC, 0x3C)) Serial.println("OLED Failed");
  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE);
  display.setTextSize(1);

  if (!LittleFS.begin(true)) Serial.println("LittleFS Failed");

  Serial.printf("[BOOT] log exists: %d, temp exists: %d, oldest bundle: %s\n",
                LittleFS.exists(LOG_FILE), LittleFS.exists(TEMP_LOG_FILE), oldestPendingBundle().c_str());
  
  // log file with a partial entry at the end, see if it truncates
  //writeTestFile(LOG_FILE, "1000,0.1,0.2,9.8,0,0,0,25.0\n2000,0.1,0.2,9.8,0,0,0,25.0\n3000,0.1,0.2");
  
  // temp test: simulating loss of power while ESP is copying to temp file
  //writeTestFile(LOG_FILE, "1000,0.1,0.2,9.8,0,0,0,25.0\n2000,0.1,0.2,9.8,0,0,0,25.0\n");
  //writeTestFile(TEMP_LOG_FILE, "1000,0.1,0.2,9.8,0,0,0,25.0\n20");   // incomplete copy

  // temp test: simulating loss of power right after ESP finished copying to temp, but no rename yet
  //LittleFS.remove(LOG_FILE);
  //writeTestFile(TEMP_LOG_FILE, "1000,0.1,0.2,9.8,0,0,0,25.0\n2000,0.1,0.2,9.8,0,0,0,25.0\n");
  
  if (LittleFS.exists(TEMP_LOG_FILE)) {
    if (LittleFS.exists(LOG_FILE)) {
      // power died during copying, temp is bad, original is ok, continue copying
      Serial.println("bad temp file, deleting it");
      LittleFS.remove(TEMP_LOG_FILE);
    } else {
      // power died before renaming, temp needs to still be renamed
      Serial.println("renaming file from good temp file");
      if (!LittleFS.rename(TEMP_LOG_FILE, LOG_FILE)) {
        Serial.println("rename failed, temp file kept");
      }
    }  
  }
  if (LittleFS.exists(LOG_FILE)){
    recordedEntries = countEntries(LOG_FILE); 
    String bundlePathOut = ""; 
    if (recordedEntries == 0) {
      Serial.println("Log has NO ENTRIES"); 
      LittleFS.remove(LOG_FILE); 
    } else { 
      if (!finalizeLog(bundlePathOut)) {
        Serial.println("Data Bundling Failed, Log still on Flash"); 
      } else {
        Serial.printf("Recovered %d entries -> %s\n", recordedEntries, bundlePathOut.c_str());
      }
    }
  }
  if (!mpu.begin()) {
    Serial.println("MPU Failed");
    display.clearDisplay();
    display.setCursor(0, 0);
    display.println("MPU6050 NOT FOUND");
    display.println("Check wiring.");
    display.display();
    while (true) {
      delay(10); 
    }
  } 
  mpu.setAccelerometerRange(MPU6050_RANGE_8_G);
  mpu.setGyroRange(MPU6050_RANGE_500_DEG);
  mpu.setFilterBandwidth(MPU6050_BAND_21_HZ);

  WiFi.mode(WIFI_STA);
  WiFi.begin();
}

void loop() {
  int currentRawReading = digitalRead(SWITCH_PIN);
  if (currentRawReading != lastRawReading) lastDebounceTime = millis();

  if ((millis() - lastDebounceTime) > DEBOUNCE_DELAY) {
    if (currentRawReading != debouncedButtonState) {
      debouncedButtonState = currentRawReading;

      if (debouncedButtonState == LOW && currentState != STATE_CALIBRATING) {
        if (currentState == STATE_IDLE) {
          File logFile = LittleFS.open(LOG_FILE, "w");
          if (logFile) logFile.close();
          recordedEntries = 0;
          lastLogTime = millis();
          currentState = STATE_RECORDING;
        } 
        else if (currentState == STATE_RECORDING) {
          display.clearDisplay();
          display.setCursor(0, 0);
          display.println("STATUS: [ SIGNING ]");
          display.println("HMAC & Uploading...");
          display.display();

          String bundlePathOut = ""; 
          bool saved = finalizeLog(bundlePathOut);
          bool success = saved && uploadBundleOverWiFi(bundlePathOut); 

          if (!saved) {
            Serial.println("Log not finalized/saved");
          } else if (!success) {
            Serial.println("Log saved but not Uploaded");
          } else {
            Serial.println("Log saved and Uploaded"); 
          }
          
          display.clearDisplay();
          display.setCursor(0, 0);
          if (success) {
            display.println("UPLOAD SUCCESS!");
            display.println("HMAC Verified.");
          } else if (saved) {
            display.println("UPLOAD FAILED!");
            display.println("Saved. Will retry.");
          } else {
            display.println("SAVE FAILED!");
          }
          display.display();
          delay(2000);

          currentState = STATE_SIGN_OFF;
        } 
        else if (currentState == STATE_SIGN_OFF) {
          currentState = STATE_IDLE;
        }
      }
    }
  }
  lastRawReading = currentRawReading;

  if (currentState == STATE_IDLE || currentState == STATE_SIGN_OFF) {
    retryPendingBundles();
  }

  sensors_event_t accel, gyro, temp;
  mpu.getEvent(&accel, &gyro, &temp);

  display.clearDisplay();
  display.setCursor(0, 0);

  switch (currentState) {
    case STATE_CALIBRATING: {
      accelXSum += accel.acceleration.x;
      accelYSum += accel.acceleration.y;
      accelZSum += accel.acceleration.z;
      gyroXSum += gyro.gyro.x;
      gyroYSum += gyro.gyro.y;
      gyroZSum += gyro.gyro.z;
      sampleCount++;
      if (sampleCount >= CALIBRATION_SAMPLES) {
        accelXOffset = accelXSum / CALIBRATION_SAMPLES;
        accelYOffset = accelYSum / CALIBRATION_SAMPLES;
        accelZOffset = (accelZSum / CALIBRATION_SAMPLES) - 9.81;
        gyroXOffset = gyroXSum / CALIBRATION_SAMPLES;
        gyroYOffset = gyroYSum / CALIBRATION_SAMPLES;
        gyroZOffset = gyroZSum / CALIBRATION_SAMPLES;
        currentState = STATE_IDLE;
      }
      delay(30);
      break;
    }

    case STATE_IDLE: {
      display.println("STATUS: [ IDLE ]");
      display.println("--------------------");
      display.println("Press Button to");
      display.println("START recording.");
      break;
    }

    case STATE_RECORDING: {
      float calAccelX = accel.acceleration.x - accelXOffset;
      float calAccelY = accel.acceleration.y - accelYOffset;
      float calAccelZ = accel.acceleration.z - accelZOffset;
      float calGyroX = gyro.gyro.x - gyroXOffset;
      float calGyroY = gyro.gyro.y - gyroYOffset;
      float calGyroZ = gyro.gyro.z - gyroZOffset;
      unsigned long now = millis();

      if (now - lastLogTime >= LOG_INTERVAL) {
        lastLogTime = now;
        recordedEntries++;
        File logFile = LittleFS.open(LOG_FILE, "a");
        if (logFile) {
          logFile.printf("%lu,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.1f\n",
                         now, calAccelX, calAccelY, calAccelZ,
                         calGyroX, calGyroY, calGyroZ, temp.temperature);
          logFile.close();
        }
      }

      display.println("STATUS: [ RECORDING ]");
      display.println("--------------------");
      display.print("Entries: ");
      display.println(recordedEntries);
      display.print("Accel Z: ");
      display.print(calAccelZ, 2);
      display.println(" m/s^2");
      break;
    }

    case STATE_SIGN_OFF: {
      display.println("STATUS: [ SIGN OFF ]");
      display.println("--------------------");
      display.print("Entries: ");
      display.println(recordedEntries);
      display.println("HMAC Signed!");
      display.println("Press button to Reset.");
      break;
    }
  }

  display.display();
  delay(20);
}