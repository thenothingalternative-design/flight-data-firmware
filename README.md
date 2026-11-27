# ESP32 To MPU6050: Telemetry Data Logger 

An ESP32 reads sensor data from an MPU6050, shows its status on an OLED, 
logs samples to internal flash, then signs the session with HMAC-SHA256 and 
uploads it to a FastAPI backend on Railway that re-computes the signature to verify the data wasn't altered. 
The code for the Railway backend is available in my other repository, flight-data-backend. 
If WiFi is unavailable or the upload fails, the signed data stays on the device and is retried automatically.
Upon power loss during a logging session, the device will keep the logs to be uploaded upon re-connection to power. 

# The Stages: 

Calibration: On boot the device averages 50 MPU6050 readings to measure its zero-offset error. 
             Keep it flat (Z axis up) and still. Later readings have these offsets subtracted.
             
Idle:        Waits for a button press. Any saved-but-unsent bundles are retried in the background every 10 s.

Recording: 	 Every 0.5 s one calibrated sample is appended to /log.txt in LittleFS. 
             The OLED shows the entry count.
             
Sign Off:    Pressing the button stops recording. The device computes an HMAC-SHA256 over the log using the shared secret, 
             saves a bundle file (/bundle_0001.json, ...) to flash, then tries to upload it. 
             The bundle is deleted only after the server accepts it.
             The device will also truncate any non-full entries at the end of a log, and it will discard any logs with 0 entries. 

After a button press on Sign Off, the device returns it's state back to IDLE. 
            

# How verification works

The ESP32 signs the bytes of the log file with the key from config.h. Note that each line ends with \n. This is important because 
the backend has to backtrack it later. I'm sure there's a more efficient way to do this, but oh well. 
The server rebuilds those bytes with "\n".join(telemetry_log) + "\n", computes its own HMAC with SHARED_SECRET, 
and compares using a constant-time check. If the signatures match, the log is stored in PostgreSQL. If not, the server returns 401.
This proves the log wasn't changed in transit and was actually produced by a device holding SHARED_SECRET. 

# Assembling the hardware: 

You can follow the instructions given in this tutorial: https://randomnerdtutorials.com/esp32-mpu-6050-accelerometer-gyroscope-arduino/. 
This tutorial is great because it also walks you through the basics of coding the MPU6050 and the OLED. 
Note that my current code requires a linear switch (a button) that toggles between the stages. You can re-create the same effect as the linear switch 
by shorting GPIO PIN 4 to GND on the ESP32 with a Dupont wire (or wire up your own linear switch to those pins on the breadboard). 

# Setting up the backend: 

Follow the steps in the README.md provided on my other repository, flight-data-backend. 
https://github.com/thenothingalternative-design/flight-data-backend . 
Note that you'll need a config.h file with the Railway Server URL and your own secret key. 
Mine's not included... because it holds my secret key. 

# Setting up files besides main.cpp: 

First, make sure your config.h is made correctly: 
```bash
#define SECRET_KEY "makeyourownsecretkey"
#define SERVER_URL "https://your-app.up.railway.app/api/v1/telemetry/upload"
``` 

Make sure your platformio.ini uses the right deps and libs: 
```bash
board_build.filesystem = littlefs

lib_deps = 
    adafruit/Adafruit MPU6050@^2.2.6
    adafruit/Adafruit SSD1306@^2.5.13
    adafruit/Adafruit GFX Library@^1.11.11
    adafruit/Adafruit Unified Sensor@^1.1.14
    tzapu/WiFiManager @ ^2.0.15-rc.1
    bblanchon/ArduinoJson@^7.0.4
```

# Using the Logger: 

After you've set everything up, press the Build button (the checkmark). 
Once it succeeds, press the Upload (-> button) to flash the code to the ESP32. 
Upon first boot, you won't have any wifi saved. Connect your phone to the "ESP32-Telemetry-Setup" 
network and choose your WiFi in the page that opens. Credentials are remembered afterwards. 

# Backend Response Codes: 

200/201 deletes the bundle (because it was a successful upload), 4xx codes (that are permanent issues, like 422, 401, 404) quarantine it as /rejected_XXXX.json, and anything else is retried every 10s (because waiting and trying again may solve those issues). 

# Notes: 

Right now, empty sessions show SAVE FAILED and setInsecure() still in use. Fixing the two is currently in progress. 
setInsecure() skips certificate checks, so it's currently test-only.
There's no replay protection yet. Resending a valid bundle gets it stored twice, which'll clog up the Postgres data table (if someone wanted to do that). Also, under more rigourous testing, the device may upload the data bundle twice to the backend if power is cut right between the first upload and the deletion of the file. 
Only the log lines are signed. pilot_id and total_entries are not, so in a later commit the HMAC will also use the log file header within its calculation. 








