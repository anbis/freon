#include <Arduino.h>
#include <SPI.h>
#include <SD.h>
#include "User_Setup.h" // Ensure this library is installed/configured if used by TFT_eSPI, otherwise comment out
#include <math.h>
#include <WiFi.h>
#include <ESPAsyncWebServer.h>
#include <ArduinoJson.h>
#include <time.h>
#include <sys/time.h> // For settimeofday

// ================= CONFIGURATION =================

const char* ssid = "Freon";
const char* password = "password";

#define LED_PIN 2

// SD Card Pins
#define SD_CS    5
#define SD_MOSI  23
#define SD_MISO  19
#define SD_SCK   18

// NTC Configuration
#define THERMISTOR_NOMINAL 10000 // 10k
#define TEMP_NOMINAL       25    // 25 C
#define B_COEFFICIENT      3950
#define SERIES_RESISTOR    10000 // 10k

// Sensor Structure for easy management
struct PressureSensorConfig {
  int pin;
  const char* type; // "LP" or "HP"
  float minPressure;
  float maxPressure;
  float minVoltage; // In Volts
  float maxVoltage; // In Volts
};

// Define Sensors here (Order matters for CSV columns)
PressureSensorConfig pressureSensors[] = {
  {34, "LP", -0.5, 3.0, 0.0, 3.3}, // ADC1_CH6
  {35, "LP", -0.5, 3.0, 0.0, 3.3}, // ADC1_CH7
  {36, "HP", 0.0, 30.0, 0.0, 3.3}, // ADC1_CH0
  {39, "HP", 0.0, 30.0, 0.0, 3.3}  // ADC1_CH3
};

const int ntcPins[] = {32, 33};

// Derived constants
const int numPressureSensors = sizeof(pressureSensors) / sizeof(pressureSensors[0]);
const int numNtcPins = sizeof(ntcPins) / sizeof(ntcPins[0]);

// ================= GLOBALS =================

String currentLogFileName = "/adc_log_0.csv";
const char* TIME_SYNC_FILE = "/timesync.txt";

AsyncWebServer server(80);
AsyncWebSocket ws("/ws");
SPIClass spi_sd(HSPI);

unsigned long lastLogTime = 0;
const long logInterval = 1000;       // 1 second
unsigned long lastSyncSaveTime = 0;
const long syncSaveInterval = 60000; // 1 minute

// ================= HELPER FUNCTIONS =================

void blinkLED(int count, int delayMs) {
  for (int i = 0; i < count; i++) {
    digitalWrite(LED_PIN, HIGH);
    delay(delayMs);
    digitalWrite(LED_PIN, LOW);
    if (i < count - 1) delay(delayMs);
  }
}

void logMessage(String message) {
  Serial.println(message);
  if (ws.count() > 0) {
    StaticJsonDocument<256> logDoc;
    logDoc["type"] = "log";
    logDoc["message"] = message;
    String jsonString;
    serializeJson(logDoc, jsonString);
    ws.textAll(jsonString);
  }
}

// Optimized NTC Reading using analogReadMilliVolts
float readNTC(int pin) {
  // Use raw ADC for calculation and convert to voltage
  uint32_t rawAdc = analogRead(pin); 
  uint32_t mv = (rawAdc / 4095.0) * 3300.0; // Convert raw ADC to millivolts
  
  // Prevent division by zero if disconnected (pull-down)
  if (mv == 0) return -273.15; 
  if (mv >= 3300) return -273.15; // Short or issue

  // Convert mV to Resistance
  // Voltage Divider: Vout = Vin * (R_NTC / (R_NTC + R_SERIES))
  // However, usually NTC is strictly: V_meas = 3.3 * R_NTC / (R_NTC + R_Series) or inverted.
  // Assuming Standard setup: GND -> NTC -> PIN -> Resistor -> 3.3V (Pullup)
  // Or: GND -> Resistor -> PIN -> NTC -> 3.3V
  
  // Using formula from your original code adjusted for mV inputs (3300mV max):
  // original: float resistance = SERIES_RESISTOR * (4095.0 - adcNTC) / adcNTC;
  // This implies NTC is on the ground side (Pull-up resistor configuration)
  float voltage = mv / 1000.0;
  float resistance = SERIES_RESISTOR * (3.3 - voltage) / voltage;

  float steinhart;
  steinhart = resistance / THERMISTOR_NOMINAL; // (R/Ro)
  steinhart = log(steinhart);                  // ln(R/Ro)
  steinhart /= B_COEFFICIENT;                  // 1/B * ln(R/Ro)
  steinhart += 1.0 / (TEMP_NOMINAL + 273.15); // + (1/To)
  steinhart = 1.0 / steinhart;                 // Invert
  steinhart -= 273.15;                         // Convert to C

  return steinhart;
}

// Convert voltage to pressure (Linear)
float getPressure(float voltage, PressureSensorConfig &config) {
  if (voltage < config.minVoltage) voltage = config.minVoltage;
  if (voltage > config.maxVoltage) voltage = config.maxVoltage;

  return ((voltage - config.minVoltage) / (config.maxVoltage - config.minVoltage)) * 
         (config.maxPressure - config.minPressure) + config.minPressure;
}

// Save internal RTC time to SD
void saveTimeSync() {
  struct timeval tv;
  gettimeofday(&tv, NULL);
  
  File timeFile = SD.open(TIME_SYNC_FILE, FILE_WRITE);
  if (timeFile) {
    timeFile.println(tv.tv_sec);
    timeFile.close();
    // Only log to serial to avoid websocket spam
    Serial.println("Time sync saved to SD."); 
  }
}

// Load time from SD to internal RTC
void loadTimeSync() {
  if (!SD.exists(TIME_SYNC_FILE)) return;
  
  File timeFile = SD.open(TIME_SYNC_FILE, FILE_READ);
  if (timeFile) {
    String line = timeFile.readStringUntil('\n');
    time_t lastEpoch = line.toInt();
    
    // Set internal time
    struct timeval tv;
    tv.tv_sec = lastEpoch;
    tv.tv_usec = 0;
    settimeofday(&tv, NULL);
    
    timeFile.close();
    logMessage("Time loaded from SD: " + String(lastEpoch));
  }
}

String findNextLogFileName() {
  int fileIndex = 0;
  String fileName;
  while (true) {
    fileName = "/adc_log_" + String(fileIndex) + ".csv";
    if (!SD.exists(fileName)) return fileName;
    fileIndex++;
    if (fileIndex > 9999) break; // Safety break
  }
  return "/adc_log_overflow.csv";
}

// ================= WEB HANDLERS =================

// MEMORY SAFE CSV READER
void readCsvPaginated(AsyncWebServerRequest *request) {
  if (!SD.exists(currentLogFileName)) {
    request->send(404, "application/json", "{\"error\":\"File not found\"}");
    return;
  }

  File dataFile = SD.open(currentLogFileName, FILE_READ);
  if (!dataFile) {
    request->send(500, "application/json", "{\"error\":\"Cannot open file\"}");
    return;
  }

  int pageSize = 10;
  if (request->hasParam("pageSize")) pageSize = request->getParam("pageSize")->value().toInt();
  int page = 1;
  if (request->hasParam("page")) page = request->getParam("page")->value().toInt();
  if (pageSize < 1) pageSize = 10;
  if (page < 1) page = 1;

  // 1. Read Header
  String headerLine = dataFile.readStringUntil('\n');
  headerLine.trim();

  // 2. Count total lines (Records) - Streaming, low RAM usage
  int totalRecords = 0;
  while (dataFile.available()) {
    if (dataFile.read() == '\n') totalRecords++;
  }
  
  // Note: readStringUntil might leave the file pos at end. 
  // If the last line didn't have \n, totalRecords might be off by 1 depending on write method.
  // Since we println(), it usually has \n.

  int totalPages = (totalRecords + pageSize - 1) / pageSize;
  if (totalPages == 0) totalPages = 1;
  if (page > totalPages) page = totalPages;

  // 3. Prepare JSON Response
  // Using chunked response is complex for ArduinoJson, simpler to create a Doc for just one page
  DynamicJsonDocument doc(8192); // Large enough for 10 rows
  doc["page"] = page;
  doc["pageSize"] = pageSize;
  doc["totalRecords"] = totalRecords;
  doc["totalPages"] = totalPages;
  JsonArray dataArray = doc.createNestedArray("data");

  // 4. Extract Headers
  // We need to parse headers to create key-value objects
  std::vector<String> headers;
  int start = 0;
  int end = headerLine.indexOf(',');
  while (end != -1) {
    headers.push_back(headerLine.substring(start, end));
    start = end + 1;
    end = headerLine.indexOf(',', start);
  }
  headers.push_back(headerLine.substring(start));

  // 5. Seek to the requested page
  // We want the *newest* data usually shown first? 
  // The original code tried to show bottom-up. Let's stick to standard top-down or bottom-up logic.
  // Original logic: "startIndex = totalRecords - (page * pageSize)" -> implying Page 1 is newest data (bottom of file).

  int skipLines = totalRecords - (page * pageSize); // Calculate how many lines to skip from start (after header)
  int linesToRead = pageSize;

  if (skipLines < 0) {
    // If last page (top of file) has fewer than pageSize records
    linesToRead += skipLines; // Reduce lines to read
    skipLines = 0; 
  }

  // Rewind to after header
  dataFile.seek(0);
  dataFile.readStringUntil('\n'); // Skip header

  // Skip lines loop
  for (int i = 0; i < skipLines; i++) {
    dataFile.readStringUntil('\n');
  }

  // Read the specific lines
  // To match original logic (Reverse order within the page), we might read them into a temp array
  // OR just send them in file order (Time ascending). Usually Time Descending is preferred for logs.
  // For simplicity and RAM safety, we send them in file order (Oldest -> Newest) for that block.
  // Frontend can reverse array.

  for (int i = 0; i < linesToRead; i++) {
    if (!dataFile.available()) break;
    String line = dataFile.readStringUntil('\n');
    line.trim();
    if (line.length() == 0) continue;

    JsonObject row = dataArray.createNestedObject();
    int c = 0;
    int lineStart = 0;
    int lineEnd = line.indexOf(',');
    
    while (lineEnd != -1 && c < headers.size()) {
      row[headers[c]] = line.substring(lineStart, lineEnd);
      lineStart = lineEnd + 1;
      lineEnd = line.indexOf(',', lineStart);
      c++;
    }
    if (c < headers.size()) {
      row[headers[c]] = line.substring(lineStart);
    }
  }

  dataFile.close();

  String response;
  serializeJson(doc, response);
  request->send(200, "application/json", response);
}

void onWebSocketEvent(AsyncWebSocket *server, AsyncWebSocketClient *client, AwsEventType type, void *arg, uint8_t *data, size_t len) {
  if (type == WS_EVT_CONNECT) {
    Serial.println("WS Connected");
  } else if (type == WS_EVT_DATA) {
    AwsFrameInfo *info = (AwsFrameInfo*)arg;
    if (info->final && info->index == 0 && info->len == len && info->opcode == WS_TEXT) {
      StaticJsonDocument<200> doc;
      DeserializationError error = deserializeJson(doc, data, len);
      if (!error) {
        if (doc["type"] == "sync_time") {
          long epoch = doc["epoch"];
          
          struct timeval tv;
          tv.tv_sec = epoch;
          tv.tv_usec = 0;
          settimeofday(&tv, NULL);
          
          saveTimeSync();
          logMessage("Time Synchronized via WS");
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
    body { font-family: sans-serif; padding: 20px; }
    .card { background: #f4f4f4; padding: 15px; margin-bottom: 10px; border-radius: 8px; }
    .log-box { height: 150px; overflow-y: scroll; background: #222; color: #0f0; padding: 5px; font-family: monospace; }
    table { width: 100%; border-collapse: collapse; margin-top: 10px; }
    th, td { border: 1px solid #ddd; padding: 8px; text-align: center; }
    th { background-color: #333; color: white; }
  </style>
</head>
<body>
  <h2>Freon Sensor Data</h2>
  <div class="card">
    <div>Time: <b id="time">--:--:--</b></div>
    <div id="sensors"></div>
  </div>

  <div class="card">
    <h3>System Logs</h3>
    <div id="system-logs" class="log-box"></div>
  </div>

  <div class="card">
    <h3>Sync Time</h3>
    <input type="datetime-local" id="sync-dt">
    <button onclick="syncTime()">Sync</button>
  </div>

  <div class="card">
    <h3>Data Log</h3>
    <button onclick="changePage(-1)">Prev</button> <span id="page-info"></span> <button onclick="changePage(1)">Next</button>
    <table id="data-table"><thead><tr id="table-header"></tr></thead><tbody id="table-body"></tbody></table>
  </div>

  <script>
    var ws = new WebSocket("ws://" + location.hostname + "/ws");
    var currentPage = 1;
    
    ws.onmessage = function(event) {
      var data = JSON.parse(event.data);
      if(data.time) document.getElementById("time").innerHTML = data.time;
      
      if(data.sensors) {
        var html = "";
        data.sensors.forEach(s => {
          html += "<div>" + s.name + ": <b>" + s.value + "</b> " + s.unit + "</div>";
        });
        document.getElementById("sensors").innerHTML = html;
      }

      if (data.type === "log") {
        var logDiv = document.getElementById("system-logs");
        logDiv.innerHTML += "<div>" + data.message + "</div>";
        logDiv.scrollTop = logDiv.scrollHeight;
      }
    };

    function syncTime() {
      var dt = document.getElementById("sync-dt").value;
      if (dt) {
        var epoch = new Date(dt).getTime() / 1000;
        ws.send(JSON.stringify({ type: "sync_time", epoch: epoch }));
      } else { alert("Select Date/Time"); }
    }

    function fetchTable(page) {
      fetch("/data?page=" + page + "&pageSize=10").then(r => r.json()).then(d => {
        var thead = document.getElementById("table-header");
        var tbody = document.getElementById("table-body");
        thead.innerHTML = ""; tbody.innerHTML = "";
        
        if (d.data.length > 0) {
          // Reverse array to show newest first for that page
          var rows = d.data.reverse(); 
          var headers = Object.keys(rows[0]);
          headers.forEach(h => { var th = document.createElement("th"); th.innerText = h; thead.appendChild(th); });
          
          rows.forEach(r => {
            var tr = document.createElement("tr");
            headers.forEach(h => { var td = document.createElement("td"); td.innerText = r[h]; tr.appendChild(td); });
            tbody.appendChild(tr);
          });
        }
        currentPage = d.page;
        document.getElementById("page-info").innerText = "Page " + d.page + " of " + d.totalPages;
      });
    }

    function changePage(delta) {
      var newP = currentPage + delta;
      if (newP > 0) fetchTable(newP);
    }
    
    // Set default datetime picker to now
    var now = new Date();
    now.setMinutes(now.getMinutes() - now.getTimezoneOffset());
    document.getElementById("sync-dt").value = now.toISOString().slice(0,16);
    
    fetchTable(1);
  </script>
</body>
</html>
)rawliteral";

// ================= SETUP =================

void setup() {
  Serial.begin(115200);
  pinMode(LED_PIN, OUTPUT);
  digitalWrite(LED_PIN, LOW);

  // Init ADC resolution
  analogReadResolution(12); // Default is 12, but good to be explicit

  // WiFi AP
  WiFi.softAP(ssid, password);
  Serial.print("AP IP: "); Serial.println(WiFi.softAPIP());

  // Web Server
  ws.onEvent(onWebSocketEvent);
  server.addHandler(&ws);
  server.on("/", HTTP_GET, [](AsyncWebServerRequest *request){ request->send_P(200, "text/html", index_html); });
  server.on("/data", HTTP_GET, readCsvPaginated);
  server.begin();

  // SD Card
  spi_sd.begin(SD_SCK, SD_MISO, SD_MOSI, SD_CS);
  if (!SD.begin(SD_CS, spi_sd)) {
    Serial.println("SD Mount Failed");
    blinkLED(5, 50); // Fast blink error
  } else {
    loadTimeSync();
    currentLogFileName = findNextLogFileName();
    logMessage("New Log: " + currentLogFileName);

    // Create Header
    File f = SD.open(currentLogFileName, FILE_WRITE);
    if (f) {
      String header = "Date_Time";
      for (int i = 0; i < numNtcPins; i++) header += ",NTC_" + String(ntcPins[i]) + "_C";
      for (int i = 0; i < numPressureSensors; i++) {
        header += ",ADC_" + String(pressureSensors[i].pin) + "_" + String(pressureSensors[i].type) + "_Bar";
      }
      f.println(header);
      f.close();
    }
  }
}

// ================= LOOP =================

void loop() {
  unsigned long now = millis();

  // Time Save periodic
  if (now - lastSyncSaveTime >= syncSaveInterval) {
    lastSyncSaveTime = now;
    saveTimeSync();
  }

  // Main Logging Loop
  if (now - lastLogTime >= logInterval) {
    lastLogTime = now;

    // 1. Get Formatted Time
    struct tm timeinfo;
    if(!getLocalTime(&timeinfo)){
      // If time not set, default
    }
    char timeStr[20];
    strftime(timeStr, sizeof(timeStr), "%d/%m/%Y %H:%M:%S", &timeinfo);

    // 2. Prepare JSON Data & CSV Line
    DynamicJsonDocument jsonDoc(1024);
    jsonDoc["time"] = timeStr;
    JsonArray sensors = jsonDoc.createNestedArray("sensors");
    
    String csvLine = String(timeStr);

    // 3. Read NTC
    for (int i = 0; i < numNtcPins; i++) {
      float temp = readNTC(ntcPins[i]);
      
      JsonObject s = sensors.createNestedObject();
      s["name"] = "NTC " + String(ntcPins[i]);
      s["value"] = String(temp, 1);
      s["unit"] = "C";
      
      csvLine += "," + String(temp, 2);
    }

    // 4. Read Pressure
    for (int i = 0; i < numPressureSensors; i++) {
      // Use raw ADC for calculation and convert to voltage
      uint32_t rawAdc = analogRead(pressureSensors[i].pin);
      float voltage = (rawAdc / 4095.0) * 3.3; // Convert raw ADC to Volts
      float pressure = getPressure(voltage, pressureSensors[i]);

      JsonObject s = sensors.createNestedObject();
      s["name"] = String(pressureSensors[i].type) + " " + String(pressureSensors[i].pin);
      s["value"] = String(pressure, 2);
      s["unit"] = "Bar";

      csvLine += "," + String(pressure, 2);
    }

    // 5. Send WS
    String jsonString;
    serializeJson(jsonDoc, jsonString);
    ws.textAll(jsonString);

    // 6. Write to SD
    File dataFile = SD.open(currentLogFileName, FILE_APPEND);
    if (dataFile) {
      dataFile.println(csvLine);
      dataFile.close();
      blinkLED(1, 50); // Short blink success
    } else {
      blinkLED(3, 50); // Fast blink fail
    }
  }
}
