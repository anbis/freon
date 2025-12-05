#include <Arduino.h>
#include <SPI.h>
#include <SD.h>
#include "User_Setup.h"
#include <math.h>
#include <WiFi.h>
#include <ESPAsyncWebServer.h>
#include <ArduinoJson.h>
#include <NTPClient.h>
#include <WiFiUdp.h>
#include <time.h>

WiFiUDP ntpUDP;
NTPClient timeClient(ntpUDP, "pool.ntp.org");

const char* TIME_SYNC_FILE = "/timesync.txt";
long timeOffset = 0; // Offset in seconds from device boot to actual time
time_t lastSyncTime = 0; // Stores the last synchronized epoch time

String currentLogFileName = "/adc_log_0.csv"; // Default file name

const char* ssid = "Freon";
const char* password = "password";

AsyncWebServer server(80);
AsyncWebSocket ws("/ws");

SPIClass spi_sd(HSPI);

#define SD_CS    5 // New SD_CS pin (non-ADC)
#define SD_MOSI  23 // New SD_MOSI pin (non-ADC)
#define SD_MISO  19 // New SD_MISO pin (non-ADC)
#define SD_SCK   18 // New SD_SCK pin (non-ADC)

#define LED_PIN 2 // Onboard LED pin

// Define NTC Thermistor pin and constants
#define THERMISTOR_NOMINAL_RESISTANCE 10000 // R0 = 10k ohms
#define TEMPERATURE_NOMINAL 25 // T0 = 25 degrees Celsius
#define B_COEFFICIENT 3950 // B value of the thermistor
#define SERIES_RESISTOR 10000 // R1 = 10k ohms (resistor in series with thermistor)

// Define ADC conversion constants
#define ADC_MAX_VALUE 4095.0 // 12-bit ADC
#define ADC_REF_VOLTAGE 3.3 // ESP32 ADC reference voltage

// Pressure sensor calibration constants
// Low pressure sensor (-0.5 to 3 bar) mapping 0V-3.3V
#define LP_MIN_PRESSURE -0.5
#define LP_MAX_PRESSURE 3.0
#define LP_MIN_VOLTAGE 0.0 // Assuming 0V corresponds to min pressure
#define LP_MAX_VOLTAGE 3.3 // Assuming 3.3V corresponds to max pressure

// High pressure sensor (0 to 30 bar) mapping 0V-3.3V
#define HP_MIN_PRESSURE 0.0
#define HP_MAX_PRESSURE 30.0
#define HP_MIN_VOLTAGE 0.0 // Assuming 0V corresponds to min pressure
#define HP_MAX_VOLTAGE 3.3 // Assuming 3.3V corresponds to max pressure


// Define ADC pins (using only ADC1 channels, 4 pressure sensor inputs)
const int adcPins[] = {34, 35, 36, 39}; // ADC1_CH6, ADC1_CH7 (Low Pressure), ADC1_CH0, ADC1_CH3 (High Pressure)
const int numAdcPins = sizeof(adcPins) / sizeof(adcPins[0]);

// Define NTC Thermistor pins (using only ADC1 channels, 2 temperature sensor inputs)
const int ntcPins[] = {32, 33}; // ADC1_CH4, ADC1_CH5
const int numNtcPins = sizeof(ntcPins) / sizeof(ntcPins[0]);


unsigned long previousMillis = 0;
const long interval = 1000; // 1 second
unsigned long lastTimeSaveMillis = 0;
const long timeSaveInterval = 60000; // 1 minute

void blinkNormal() {
  digitalWrite(LED_PIN, HIGH);
  delay(150); // On for 50ms
  digitalWrite(LED_PIN, LOW);
}

void blinkFast() {
  digitalWrite(LED_PIN, HIGH);
  delay(50); // On for 50ms
  digitalWrite(LED_PIN, LOW);
  delay(50); // Off for 50ms
  digitalWrite(LED_PIN, HIGH);
  delay(50); // On for 50ms
  digitalWrite(LED_PIN, LOW);
}

void logMessage(String message) {
  Serial.println(message);
  StaticJsonDocument<128> logDoc;
  logDoc["type"] = "log";
  logDoc["message"] = message;
  String jsonString;
  serializeJson(logDoc, jsonString);
  ws.textAll(jsonString);
}

float readNTC(int pin) {
  int adcNTC = analogRead(pin);
  float resistance = SERIES_RESISTOR * (4095.0 - adcNTC) / adcNTC;
  float steinhart;
  steinhart = resistance / THERMISTOR_NOMINAL_RESISTANCE;
  steinhart = log(steinhart);
  steinhart /= B_COEFFICIENT;
  steinhart += 1.0 / (TEMPERATURE_NOMINAL + 273.15);
  steinhart = 1.0 / steinhart;
  steinhart -= 273.15;
  return steinhart;
}

// Function to convert raw ADC value to voltage
float convertAdcToVoltage(int rawAdcValue) {
  return (rawAdcValue * ADC_REF_VOLTAGE) / ADC_MAX_VALUE;
}

// Function to convert voltage to pressure using linear scaling
float convertVoltageToPressure(float voltage, float min_pressure, float max_pressure, float min_voltage, float max_voltage) {
  if (voltage < min_voltage) voltage = min_voltage;
  if (voltage > max_voltage) voltage = max_voltage;
  
  float pressure = ((voltage - min_voltage) / (max_voltage - min_voltage)) * (max_pressure - min_pressure) + min_pressure;
  return pressure;
}

void saveTimeSync() {
  File timeFile = SD.open(TIME_SYNC_FILE, FILE_WRITE);
  if (timeFile) {
    timeFile.println(lastSyncTime);
    timeFile.close();
    logMessage("Time sync saved to SD card.");
  } else {
    logMessage("Error saving time sync to SD card!");
  }
}

void loadTimeSync() {
  File timeFile = SD.open(TIME_SYNC_FILE, FILE_READ);
  if (timeFile) {
    String line = timeFile.readStringUntil('\n');
    lastSyncTime = line.toInt();
    timeOffset = lastSyncTime - (millis() / 1000);
    timeFile.close();
    logMessage("Time sync loaded from SD card: " + String(lastSyncTime));
  } else {
    logMessage("No previous time sync found on SD card.");
  }
}

String findNextLogFileName() {
  int fileIndex = 0;
  String fileName;
  while (true) {
    fileName = "/adc_log_" + String(fileIndex) + ".csv";
    if (!SD.exists(fileName)) {
      return fileName;
    }
    fileIndex++;
  }
}

// Helper to read and parse CSV data for pagination
void readCsvPaginated(AsyncWebServerRequest *request) {
  File dataFile = SD.open(currentLogFileName, FILE_READ);
  if (!dataFile) {
    request->send(500, "application/json", "{\"error\":\"Error opening " + currentLogFileName + "\"}");
    return;
  }

  int pageSize = 10;
  if (request->hasParam("pageSize")) {
    pageSize = request->getParam("pageSize")->value().toInt();
    if (pageSize <= 0 || pageSize > 1000) pageSize = 10; // Cap page size
  }

  int page = 1;
  if (request->hasParam("page")) {
    page = request->getParam("page")->value().toInt();
    if (page <= 0) page = 1;
  }

  String headerLine = dataFile.readStringUntil('\n');
  headerLine.trim();
  String headers[20]; // Max 20 columns
  int colCount = 0;
  int lastComma = -1;
  for (int i = 0; i < headerLine.length(); i++) {
    if (headerLine.charAt(i) == ',') {
      headers[colCount++] = headerLine.substring(lastComma + 1, i);
      lastComma = i;
    }
  }
  headers[colCount++] = headerLine.substring(lastComma + 1);

  // Read all lines into a vector of strings
  std::vector<String> lines;
  while (dataFile.available()) {
    String line = dataFile.readStringUntil('\n');
    line.trim();
    if (line.length() > 0) {
      lines.push_back(line);
    }
  }
  dataFile.close();

  int totalRecords = lines.size();
  int totalPages = (totalRecords + pageSize - 1) / pageSize;
  if (page > totalPages && totalPages > 0) page = totalPages;

  DynamicJsonDocument doc(4096); // Adjust size as needed
  doc["page"] = page;
  doc["pageSize"] = pageSize;
  doc["totalRecords"] = totalRecords;
  doc["totalPages"] = totalPages;

  JsonArray dataArray = doc.createNestedArray("data");

  int startIndex = totalRecords - (page * pageSize);
  int endIndex = totalRecords - ((page - 1) * pageSize);

  if (startIndex < 0) startIndex = 0;
  if (endIndex > totalRecords) endIndex = totalRecords;

  for (int i = endIndex - 1; i >= startIndex; i--) {
    String line = lines[i];
    DynamicJsonDocument rowDoc(512); // Adjust size as needed
    lastComma = -1;
    int currentCol = 0;
    for (int j = 0; j < line.length(); j++) {
      if (line.charAt(j) == ',') {
        if (currentCol < colCount) {
          rowDoc[headers[currentCol]] = line.substring(lastComma + 1, j);
        }
        lastComma = j;
        currentCol++;
      }
    }
    if (currentCol < colCount) {
      rowDoc[headers[currentCol]] = line.substring(lastComma + 1);
    }
    dataArray.add(rowDoc);
  }

  String jsonResponse;
  serializeJson(doc, jsonResponse);
  request->send(200, "application/json", jsonResponse);
}


void onWebSocketEvent(AsyncWebSocket *server, AsyncWebSocketClient *client, AwsEventType type, void *arg, uint8_t *data, size_t len) {
  if (type == WS_EVT_CONNECT) {
    Serial.println("WebSocket client connected");
  } else if (type == WS_EVT_DISCONNECT) {
    Serial.println("WebSocket client disconnected");
  } else if (type == WS_EVT_DATA) {
    AwsFrameInfo *info = (AwsFrameInfo*)arg;
    if (info->final && info->index == 0 && info->len == len && info->opcode == WS_TEXT) {
      DynamicJsonDocument doc(256);
      DeserializationError error = deserializeJson(doc, data, len);
      if (!error) {
        if (doc["type"] == "sync_time") {
          long epoch = doc["epoch"];
          timeOffset = epoch - (millis() / 1000);
          lastSyncTime = epoch;
          saveTimeSync();
          Serial.print("Time synchronized to: ");
          Serial.println(epoch);
        }
      }
    }
  }
}

const char index_html[] PROGMEM = R"rawliteral(
<!DOCTYPE html>
<html>
<head>
  <title>Freon Data</title>
  <meta name="viewport" content="width=device-width, initial-scale=1">
  <style>
    body { font-family: Arial, sans-serif; }
    .container { padding: 20px; }
    .sensor { margin-bottom: 10px; }
  </style>
</head>
<body>
  <div class="container">
    <h1>Sensor Readings</h1>
    <div class="sensor">Current Time: <span id="current-time"></span></div>
    <div id="ntc-temperatures"></div>
    <div id="adc-values"></div>

    <h2>System Logs</h2>
    <div id="system-logs" style="height: 150px; overflow-y: scroll; border: 1px solid #ccc; padding: 5px; margin-bottom: 20px;"></div>

    <h2>Time Synchronization</h2>
    <div>
      <label for="date-input">Date:</label>
      <input type="date" id="date-input">
    </div>
    <div>
      <label for="time-input">Time:</label>
      <input type="time" id="time-input">
    </div>
    <button onclick="syncTime()">Sync Time</button>

    <h2>Live Data Table</h2>
    <button onclick="fetchTableData(currentPage)">Refresh Table</button>
    <table id="data-table" border="1" style="width:100%; border-collapse: collapse; margin-top: 10px;">
      <thead>
        <tr id="table-header"></tr>
      </thead>
      <tbody id="table-body">
      </tbody>
    </table>
    <div id="pagination-controls" style="margin-top: 10px;">
      <button onclick="changePage(-1)" id="prev-btn">Previous</button>
      <span id="page-info"></span>
      <button onclick="changePage(1)" id="next-btn">Next</button>
    </div>

  </div>

  <script>
    var currentPage = 1;
    var totalPages = 1;

    // Global arrays for pin numbers (updated for ADC1 channels only, 2 NTC, 4 ADC)
    var NTC_PINS = [32, 33];
    var ADC_PINS = [34, 35, 36, 39];

    var websocket = new WebSocket("ws://" + window.location.hostname + "/ws");
    websocket.onmessage = function(event) {
      var data = JSON.parse(event.data);
      document.getElementById("current-time").innerHTML = data.currentTime;
      var ntcHtml = "";
      for (var i = 0; i < data.ntc_temperatures.length; i++) {
        ntcHtml += "<div class='sensor'>NTC " + data.ntc_pins[i] + ": " + data.ntc_temperatures[i] + " C</div>";
      }
      document.getElementById("ntc-temperatures").innerHTML = ntcHtml;
      var adcHtml = "";
      for (var i = 0; i < data.adc_pressures.length; i++) { // Use adc_pressures for display
        var sensorType = (i < 2) ? "LP" : "HP"; // Assuming first 2 are LP, next 2 are HP
        adcHtml += "<div class='sensor'>ADC " + data.adc_pins[i] + " (" + sensorType + "): " + data.adc_pressures[i] + " Bar</div>";
      }
      document.getElementById("adc-values").innerHTML = adcHtml;

      if (data.type === "log") {
        var logDiv = document.getElementById("system-logs");
        logDiv.innerHTML += "<div>" + data.message + "</div>";
        logDiv.scrollTop = logDiv.scrollHeight; // Auto-scroll to bottom
      }
    };

    function syncTime() {
      var date = document.getElementById("date-input").value;
      var time = document.getElementById("time-input").value;
      if (date && time) {
        var datetime = new Date(date + "T" + time);
        var epoch = datetime.getTime() / 1000;
        websocket.send(JSON.stringify({ type: "sync_time", epoch: epoch }));
        alert("Time sync request sent: " + datetime.toLocaleString());
      } else {
        alert("Please select both date and time.");
      }
    }

    function fetchTableData(page) {
      fetch("/data?page=" + page + "&pageSize=10")
        .then(response => response.json())
        .then(data => {
          var tableHeader = document.getElementById("table-header");
          var tableBody = document.getElementById("table-body");
          tableHeader.innerHTML = "";
          tableBody.innerHTML = "";

          if (data.data.length > 0) {
            // Create header row
            var headers = Object.keys(data.data[0]);
            headers.forEach(headerText => {
              var th = document.createElement("th");
              th.textContent = headerText;
              tableHeader.appendChild(th);
            });

            // Populate table body
            data.data.forEach(rowData => {
              var tr = document.createElement("tr");
              headers.forEach(headerText => {
                var td = document.createElement("td");
                td.textContent = rowData[headerText];
                tr.appendChild(td);
              });
              tableBody.appendChild(tr);
            });
          } else {
            tableBody.innerHTML = "<tr><td colspan='" + headers.length + "'>No data available.</td></tr>";
          }

          currentPage = data.page;
          totalPages = data.totalPages;
          document.getElementById("page-info").textContent = "Page " + currentPage + " of " + totalPages;
          document.getElementById("prev-btn").disabled = currentPage === 1;
          document.getElementById("next-btn").disabled = currentPage === totalPages;
        })
        .catch(error => console.error("Error fetching table data:", error));
    }

    function changePage(delta) {
      var newPage = currentPage + delta;
      if (newPage >= 1 && newPage <= totalPages) {
        fetchTableData(newPage);
      }
    }

    // Initial load of table data
    fetchTableData(currentPage);
  </script>
</body>
</html>
)rawliteral";

void setup() {
  Serial.begin(115200);
  pinMode(LED_PIN, OUTPUT);
  digitalWrite(LED_PIN, LOW); // Ensure LED is off initially

  // Setup WiFi AP
  WiFi.softAP(ssid, password);
  IPAddress myIP = WiFi.softAPIP();
  Serial.print("AP IP address: ");
  Serial.println(myIP);

  ws.onEvent(onWebSocketEvent);
  server.addHandler(&ws);

  server.on("/", HTTP_GET, [](AsyncWebServerRequest *request){
    request->send_P(200, "text/html", index_html);
  });

  server.on("/data", HTTP_GET, [](AsyncWebServerRequest *request){
    readCsvPaginated(request);
  });

  server.begin();

  spi_sd.begin(SD_SCK, SD_MISO, SD_MOSI, SD_CS);

  if (!SD.begin(SD_CS, spi_sd)) {
    logMessage("Card Mount Failed. Attempting to format as FAT32...");
    // Attempt to format the SD card
    if (SD.cardType() != CARD_NONE) { // Check if card is present before formatting
      logMessage("Attempting to format SD card as FAT32...");
      if (false /* SD.h (SDFS) does not have a formatSD() method. Consider using SD_MMC.h for formatting. */) {
        logMessage("SD card successfully formatted to FAT32! Re-initializing...");
        SD.end(); // Close current connection
        delay(100);
        if (!SD.begin(SD_CS, spi_sd)) {
          logMessage("SD Card re-initialization after format failed! Giving up.");
          return;
        } else {
          logMessage("SD card mounted successfully after formatting.");
        }
      } else {
        logMessage("SD card formatting failed!");
        return;
      }
    } else {
      logMessage("No SD card detected to format.");
      return;
    }
  }

  loadTimeSync(); // Load last synchronized time from SD card

  // Find next available log file name
  currentLogFileName = findNextLogFileName();
  logMessage("Current log file: " + currentLogFileName);

  // Write CSV header to the new file
  File dataFile = SD.open(currentLogFileName, FILE_WRITE);
  if (dataFile) {
    String header = "Date_Time";
    for (int i = 0; i < numNtcPins; i++) {
      header += ",NTC_";
      header += ntcPins[i];
      header += "_C";
    }
    // Generate header for ADC pressure pins
    for (int i = 0; i < numAdcPins; i++) {
      header += ",ADC_";
      header += adcPins[i];
      if (i < 2) { // Assuming the first 2 adcPins are low pressure sensors
        header += "_LP_Bar";
      } else { // The next 2 adcPins are high pressure sensors
        header += "_HP_Bar";
      }
    }
    dataFile.println(header);
    dataFile.close();
  } else {
    logMessage("Error opening " + currentLogFileName);
  }
}

void loop() {
  unsigned long currentMillis = millis();

  if (currentMillis - lastTimeSaveMillis >= timeSaveInterval) {
    lastTimeSaveMillis = currentMillis;
    saveTimeSync();
  }

  if (currentMillis - previousMillis >= interval) {
    previousMillis = currentMillis;

    // Calculate current time
    time_t nowEpoch = (millis() / 1000) + timeOffset;
    struct tm * timeinfo;
    timeinfo = localtime(&nowEpoch);

    char timeChar[9]; // HH:MM:SS\0
    strftime(timeChar, sizeof(timeChar), "%H:%M:%S", timeinfo);
    String currentTimeStr = String(timeChar);

    char dateChar[11]; // DD/MM/YYYY\0
    strftime(dateChar, sizeof(dateChar), "%d/%m/%Y", timeinfo);
    String currentDateStr = String(dateChar);

    float ntcTemperatures[numNtcPins];
    for (int i = 0; i < numNtcPins; i++) {
      ntcTemperatures[i] = readNTC(ntcPins[i]);
    }

    StaticJsonDocument<512> jsonDoc;
    jsonDoc["currentTime"] = currentTimeStr;
    JsonArray adcValues = jsonDoc.createNestedArray("adc");
    JsonArray adcPinsJson = jsonDoc.createNestedArray("adc_pins");
    JsonArray ntcTemperaturesJson = jsonDoc.createNestedArray("ntc_temperatures");
    JsonArray ntcPinsJson = jsonDoc.createNestedArray("ntc_pins");

    JsonArray adcPressures = jsonDoc.createNestedArray("adc_pressures"); // New array for pressure values
    // Read NTC temperatures
    String dataLine = currentTimeStr; // Use formatted time for SD card timestamp

    for (int i = 0; i < numNtcPins; i++) {
      ntcTemperaturesJson.add(String(ntcTemperatures[i], 2));
      ntcPinsJson.add(ntcPins[i]);
      dataLine += ",";
      dataLine += String(ntcTemperatures[i], 2);
    }

    for (int i = 0; i < numAdcPins; i++) {
      int rawAdcValue = analogRead(adcPins[i]);
      float voltageValue = convertAdcToVoltage(rawAdcValue);
      float pressureValue;

      // Determine if it's a low or high pressure sensor
      if (i < 2) { // Assuming the first 2 adcPins are low pressure sensors (GPIO 34, 35)
        pressureValue = convertVoltageToPressure(voltageValue, LP_MIN_PRESSURE, LP_MAX_PRESSURE, LP_MIN_VOLTAGE, LP_MAX_VOLTAGE);
      } else { // The next 2 adcPins are high pressure sensors (GPIO 36, 39)
        pressureValue = convertVoltageToPressure(voltageValue, HP_MIN_PRESSURE, HP_MAX_PRESSURE, HP_MIN_VOLTAGE, HP_MAX_VOLTAGE);
      }
      
      adcValues.add(String(voltageValue, 2)); // Add voltage to the general ADC values (for display if needed)
      adcPinsJson.add(adcPins[i]);
      adcPressures.add(String(pressureValue, 2)); // Add pressure value to new array

      dataLine += ",";
      dataLine += String(pressureValue, 2); // Log pressure value with 2 decimal places
    }

    String jsonString;
    serializeJson(jsonDoc, jsonString);
    ws.textAll(jsonString);

    File dataFile = SD.open(currentLogFileName, FILE_APPEND);
    bool sdWriteSuccess = false;
    if (dataFile) {
      dataFile.println(dataLine);
      dataFile.close();
      sdWriteSuccess = true;
    }

    if (sdWriteSuccess) {
      blinkNormal();
      logMessage("SD write OK, normal blink.");
    } else {
      blinkFast();
      logMessage("SD write FAILED, fast blink.");
    }
  }
}
