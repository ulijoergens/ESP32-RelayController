#include <MqttClient.h>

/*
 *******************************************************************************

   Purpose: Example of using the Arduino MqttClient with Esp8266WiFiClient.
   Project URL: https://github.com/monstrenyatko/ArduinoMqtt

 *******************************************************************************
   Copyright Oleg Kovalenko 2017.

   Distributed under the MIT License.
   (See accompanying file LICENSE or copy at http://opensource.org/licenses/MIT)
 *******************************************************************************
*/

#include <skeleton.h>
#include "SensorStatusSSE.h"
#include <WebUI.h>
#include <EEPROM.h>
#include <StreamUtils.h>

#define HW_UART_SPEED 115200L
#define BUFFER_SIZE 46000

static char MQTT_TOPIC_SWITCH[64];
static char MQTT_TOPIC_STATUS[64];
static char MQTT_TOPIC_RESET[64];
static char MQTT_TOPIC_CONFIG_REQ[] = "actors/config/request";
static char MQTT_TOPIC_CONFIG_RESP[] = "actors/config/response";
// DynamicJsonBuffer jsonBuffer(BUFFER_SIZE);
static char buf[BUF_MAX] = "ESP2866 channel ";

static MqttClient* mqtt = NULL;
static WiFiClient network;

volatile unsigned long timeSpent = 1;
unsigned long prevMillis = 0;

// Relay board templates: channel -> GPIO of the relay boards in use, and
// per channel whether it switches on at HIGH (activeHigh bit set) or at LOW.
// A template is the starting point; the device's actual mapping (GPIO per
// channel and polarity, editable on the Relay setup page) is stored in its
// config ("gpio", "ahi"; "board" names the template it matches, or
// "custom"), so it survives restarts and one firmware fits all boards. The
// mappings used to be edited in the code for each device.
#define GPIO_MAX (uint16_t) 16   // array size: the largest template
struct RelayBoard {
  const char *id;
  const char *name;
  uint16_t channels;
  uint16_t gpio[GPIO_MAX];
  uint16_t activeHigh;   // bit n set: channel n is on at HIGH
};
static const RelayBoard relayBoards[] = {
  { "16ch", "16 channels (irrigation)",  16, { 23, 22, 21, 19, 18, 17, 5, 16, 4, 15, 32, 33, 25, 26, 27, 14 }, 0x0000 },
  { "8ch",  "8 channels (irrigation2)",   8, { 32, 33, 25, 26, 27, 14, 12, 13 }, 0x0000 },
  { "4ch",  "4 channels (bench board)",   4, { 33, 25, 26, 27 }, 0x0003 },   // 0/1 on at HIGH, 2/3 on at LOW
};
#define RELAY_BOARD_COUNT (sizeof(relayBoards) / sizeof(relayBoards[0]))
// template for a config without "board" (the mapping master had since 68ee443);
// build with -DRELAY_BOARD_DEFAULT='"16ch"' for a 16-channel board without one
#ifndef RELAY_BOARD_DEFAULT
#define RELAY_BOARD_DEFAULT "8ch"
#endif
static RelayBoard cur;                    // the mapping in use (from the config or a template)
static const RelayBoard *board = NULL;    // &cur once set
static uint16_t numChannels = 0;
static long gpio_timer[GPIO_MAX];
static long gpio_status[GPIO_MAX];
static uint16_t channel2gpio[GPIO_MAX];
static uint32_t restartAt = 0;   // after a mapping change

// GPIOs a relay may use: outputs that are not flash (6-11), UART0 (1, 3),
// input-only (34-39) or GPIO 0 (boot button)
static const uint8_t relayPins[] = { 2, 4, 5, 12, 13, 14, 15, 16, 17, 18, 19, 21, 22, 23, 25, 26, 27, 32, 33 };
static bool isRelayPin(int pin) {
  for (uint8_t p : relayPins) if (p == pin) return true;
  return false;
}

// output level for a channel of the current board
static int relayLevel(int channel, bool on) {
  bool high = (board->activeHigh >> channel) & 1;
  return on == high ? HIGH : LOW;
}

static const RelayBoard *findBoard(const char *id) {
  for (size_t i = 0; i < RELAY_BOARD_COUNT; i++)
    if (strcmp(relayBoards[i].id, id) == 0) return &relayBoards[i];
  return NULL;
}

// names a mapping after the template it equals, or "custom"
static void nameMapping(RelayBoard &b) {
  for (size_t t = 0; t < RELAY_BOARD_COUNT; t++) {
    const RelayBoard &r = relayBoards[t];
    if (r.channels == b.channels && r.activeHigh == b.activeHigh && !memcmp(r.gpio, b.gpio, b.channels * sizeof(uint16_t))) {
      b.id = r.id; b.name = r.name; return;
    }
  }
  b.id = "custom"; b.name = "Custom mapping";
}

// checks a mapping: 1-16 channels, relay-capable GPIOs, none twice
static String checkMapping(const RelayBoard &b) {
  if (b.channels < 1 || b.channels > GPIO_MAX) return "The number of channels must be 1 to 16.";
  for (int i = 0; i < b.channels; i++) {
    if (!isRelayPin(b.gpio[i])) return "Channel " + String(i) + ": GPIO " + String(b.gpio[i]) + " cannot drive a relay.";
    for (int k = 0; k < i; k++)
      if (b.gpio[k] == b.gpio[i]) return "GPIO " + String(b.gpio[i]) + " is used by channels " + String(k) + " and " + String(i) + ".";
  }
  return "";
}

// the mapping in a config: "gpio"/"ahi" if valid, else the template named by
// "board"; false if neither
static bool mappingFromConfig(JsonDocument &doc, RelayBoard &out) {
  JsonArray g = doc["gpio"].as<JsonArray>();
  if (!g.isNull() && g.size() >= 1 && g.size() <= GPIO_MAX) {
    RelayBoard b = {};
    b.channels = g.size();
    for (int i = 0; i < b.channels; i++) b.gpio[i] = g[i].as<int>();
    b.activeHigh = (doc["ahi"] | 0) & ((1u << b.channels) - 1);
    if (checkMapping(b).length() == 0) { nameMapping(b); out = b; return true; }
    log_w("Relay mapping in the config is invalid: %s", checkMapping(b).c_str());
  }
  const RelayBoard *t = findBoard(doc["board"] | "");
  if (t) { out = *t; return true; }
  return false;
}

static void useTemplate(const char *id) {
  const RelayBoard *t = findBoard(id);
  cur = t ? *t : relayBoards[0];
}

// The mapping in the stored JSON config, read before webui.setup() so the
// relays can be switched off at their own levels first. false: none stored
// (or the old binary config, which webui.setup() migrates).
static bool loadStoredMapping() {
  if (!EEPROM.begin(512)) return false;
  bool ok = false;
  if (EEPROM.read(0) == '{') {
    JsonDocument doc;
    EepromStream stream(0, 512);
    if (!deserializeJson(doc, stream)) ok = mappingFromConfig(doc, cur);
  }
  EEPROM.end();
  return ok;
}
const char* tbuf = "tick...";
MqttClient::Message message;
MqttClient::Message tmessage;

int otaProgress = 0;
int otaTotal = 0;
static String otaMessage = "Inactive.";

volatile int interruptCounter = 0;
int numberOfInterrupts = 0;

hw_timer_t* timer = NULL;
volatile SemaphoreHandle_t timerSemaphore;
portMUX_TYPE timerMux = portMUX_INITIALIZER_UNLOCKED;

volatile uint32_t isrCounter = 0;
volatile uint32_t lastIsrAt = 0;

AsyncEventSource *sensorstatusevents = NULL;

// {"switch0":1,...,"timer0":42,...}: state and remaining auto-off seconds
// (onTimerCB switches a channel off when its timer reaches 1)
static String switchJson() {
  String json = "{";
  for (int i = 0; i < numChannels; i++)
    json += (i ? ",\"switch" : "\"switch") + String(i) + "\":" + String(gpio_status[i]);
  for (int i = 0; i < numChannels; i++)
    json += ",\"timer" + String(i) + "\":" + String(gpio_status[i] && gpio_timer[i] > 1 ? gpio_timer[i] - 1 : 0);
  return json + "}";
}

static void onTimerCB() {
  for (int i = 0; i < numChannels; i++) {
    //    if (gpio_timer[i] > 0) LOG_PRINTFLN("%d: %d", i, gpio_timer[i] );
    if (gpio_timer[i] > 1) {
      gpio_timer[i]--;
    }
    if (gpio_status[i] != 0 && gpio_timer[i] == 1) {
      digitalWrite(channel2gpio[i], relayLevel(i, false));
      gpio_status[i] = 0;
      gpio_timer[i] = 0;
    }
  }
}

static WebUI webui;

// ============== Setup all objects ============================================
void setup() {
  // Setup hardware serial for logging
  Serial.begin(HW_UART_SPEED);

  while (!Serial)
    ;
  // Every relay off before anything else, at its own off level: the
  // templates differ in polarity (GPIO 33 is off at HIGH on the irrigation
  // boards and at LOW on the bench board), so read the stored template now
  // instead of waiting for webui.setup().
  if (!loadStoredMapping()) useTemplate(RELAY_BOARD_DEFAULT);
  board = &cur;
  for (int i = 0; i < board->channels; i++) {
    digitalWrite(board->gpio[i], relayLevel(i, false));
    pinMode(board->gpio[i], OUTPUT);
    digitalWrite(board->gpio[i], relayLevel(i, false));
  }

  webui.setLoadConfigJsonCB(loadConfigJsonCB);
  webui.setSaveConfigJsonCB(saveConfigJsonCB);
  webui.setTitle("Irrigation controller");
  webui.setup();   // loads the config (the same template; or migrates an old one)

  numChannels = board->channels;
  memcpy(channel2gpio, board->gpio, sizeof(channel2gpio));
  log_i("Relay board %s: %d channels.", board->id, numChannels);
  for (int i = 0; i < GPIO_MAX; i++) {
    gpio_timer[i] = 0;
    gpio_status[i] = 0;
  }
  webui.setGPIOmapping(channel2gpio, numChannels);
  sprintf(MQTT_TOPIC_SWITCH, "actors/%s/switch", webui.getMqttid());
  sprintf(MQTT_TOPIC_STATUS, "actors/%s/status", webui.getMqttid());
  webui.setTimerCB(&onTimerCB);
  webui.setSubscribeCB(mySubscribeCallback);
  webui.setPublishCB(publishData);
  webui.on("/", handleRootSSE);
  webui.on("/getSwitchData", handlerGetData);
  webui.on("/switchGpio", handlerSwitchGpio);
  webui.on("/relaySetup", HTTP_GET, handleRelaySetupForm);
  webui.on("/relaySetup", HTTP_POST, handleRelaySetup);
  webui.addMenuItem("Switches", "/");
  webui.addMenuItem("Relay setup", "/relaySetup");
  sensorstatusevents = new AsyncEventSource("/sensorstatusevents");
  sensorstatusevents->onConnect([](AsyncEventSourceClient *client){
    if(client->lastId()){
      log_w("Sensor Status Client reconnected! Last message ID that it got is: %u\n", client->lastId());
    }
    //send event with message "hello!", id current millis
    // and set reconnect delay to 1 second
  });

  webui.addSSEHandler(sensorstatusevents);

  // Create semaphore to inform us when the timer has fired
  Serial.println("Setup timer...");
  //  timerSemaphore = xSemaphoreCreateBinary();

  // Use 1st timer of 4 (counted from zero).
  // Set 80 divider for prescaler (see ESP32 Technical Reference Manual for more
  // info).
  //  timer = timerBegin(0, 80, true);

  // Attach onTimer function to our timer.
  //  timerAttachInterrupt(timer, &onTimer, true);

  // Set alarm to call onTimer function every second (value in microseconds).
  // Repeat the alarm (third parameter)
  //  timerAlarmWrite(timer, 1000000, true);

  // Start an alarm
  //  Serial.println("Enable timer...");
  //  timerAlarmEnable(timer);
}


// ============== Main loop ====================================================
void loop() {
  // Check connection status
  webui.loop();
  if (restartAt && (int32_t) (millis() - restartAt) >= 0) ESP.restart();
}
/*
  void myPublishCallback() {
  // Serial.println("My PublishCallback called.");
  }
*/
void publishData(void* pvParameters) {  // void * pvParameters ) {
                                        //  Serial.println("PublishCB triggered");
  char pubbuf[1024] = "";
  sprintf(pubbuf,"{'c':%d,'l':[",numChannels);

  for (int i = 0; i < numChannels; i++) {
    if (i > 0) strcat(pubbuf, ",");
    char pinbuf[128] = "";
    sprintf(pinbuf, "{'c':%d,'n':%d,'t':%d}", i, gpio_status[i], gpio_timer[i]);
    strcat(pubbuf, pinbuf);
  }
  strcat(pubbuf, "]}");
  //  Serial.printf("Publish %s to %s\n", pubbuf, MQTT_TOPIC_STATUS);
  MqttClient::Message message;
  message.qos = MqttClient::QOS0;
  message.retained = false;
  message.dup = false;
  message.payload = (void*)pubbuf;
  message.payloadLen = strlen(pubbuf) + 1;
  webui.publish(MQTT_TOPIC_STATUS, message);
  String json = switchJson();
//  Serial.println(json);
  if(sensorstatusevents)
    sensorstatusevents->send(json.c_str());
//  if(sensorstatusevents)
//    webui.sendSSEEvent(sensorstatusevents,json);
}

// ============== Subscription callbacks ========================================
void mySubscribeCallback() {
  Serial.println("My SubscribeCallback called.");
  MqttClient::Error::type err = webui.subscribe(MQTT_TOPIC_SWITCH, MqttClient::QOS0, processMessage);
  Serial.printf("subscription return code: %d\n", err);
  Serial.println(err);
}

void processMessage(MqttClient::MessageData& md) {
  Serial.println("processMessage callback triggered.");
  const MqttClient::Message& msg = md.message;
  StaticJsonDocument<200> jsonBuffer;
  static char payload[BUF_MAX];
  memcpy(payload, msg.payload, msg.payloadLen);
  payload[msg.payloadLen] = '\0';
  Serial.printf(
    "Message arrived: qos %d, retained %d, dup %d, packetid %d, payload:[%s]\n",
    msg.qos, msg.retained, msg.dup, msg.id, payload);
  deserializeJson(jsonBuffer, payload);
  JsonObject root = jsonBuffer.as<JsonObject>();
  int channel = root["n"];
  int value = root["v"];
  int timer = root["t"];
  if (channel < 0 || channel >= numChannels) {   // e.g. a 16-channel command to an 8-channel board
    log_w("Switch message for channel %d ignored: this board has %d channels.", channel, numChannels);
    return;
  }
  // LOG_PRINTFLN( "Message parsed: %d, %d, %d", channel, value, timer );

  if (value > 0) {
    gpio_timer[channel] = timer;
    gpio_status[channel] = 1;
    //    LOG_PRINTFLN("Set timer %i: %i", channel, gpio_timer[channel]);
  } else {
    gpio_status[channel] = 0;
    gpio_timer[channel] = 0;
  }
  digitalWrite(channel2gpio[channel], relayLevel(channel, value > 0));
}



static const char relayStyle[] PROGMEM =
  "<style>.relay{display:grid;grid-template-columns:minmax(0,1fr) 7rem auto;gap:12px;align-items:center;"
  "min-height:52px;border-top:1px solid var(--bd);padding-top:10px}.relay:first-of-type{border-top:0;padding-top:0}"
  ".relay input[type=number]{width:100%}</style>";

void handleRootSSE(AsyncWebServerRequest *request) {
  String out = webui.pageStart("Switches", "/", relayStyle);
  out += "<section class='card wide'><h2>Switches</h2>";
  for (int i = 0; i < numChannels; i++) {
    bool on = gpio_status[i] != 0;
    String n = String(i);
    out += "<div class='relay'><label class='sw' for='s" + n + "' style='min-height:0'><span class='lbl'>Switch " + n
           + "<small id='st" + n + "'>" + String(on ? "On" : "Off") + "</small></span></label>";
    out += "<input type='number' min='0' id='t" + n + "' value='0' aria-label='Auto-off for switch " + n + " in seconds'>";
    out += "<input type='checkbox' class='toggle' id='s" + n + "' data-ch='" + n + "'" + (on ? " checked" : "") + "></div>";
  }
  out += "<p class='hint'>Auto-off: seconds after which a switch turns itself off; 0 keeps it on. Set it before switching on.</p></section>";
  out += "<section class='card'><h2>Relay board</h2><dl class='rows'><dt>Mapping</dt><dd>" + String(board->name) + "</dd>";
  out += "<dt>Channel → GPIO</dt><dd>";
  for (int i = 0; i < numChannels; i++) out += (i ? ", " : "") + String(i) + "→" + String(channel2gpio[i]);
  out += "</dd><dt>On at HIGH</dt><dd>";
  String high;
  for (int i = 0; i < numChannels; i++) if ((board->activeHigh >> i) & 1) high += (high.length() ? ", " : "") + String(i);
  out += high.length() ? "channel " + high : String("none (all on at LOW)");
  out += "</dd></dl><div class='btns'><a class='btn' href='/relaySetup'>Change</a></div></section>";
  out += sensorstatussse;
  out += webui.pageEnd();
  AsyncWebServerResponse *response = request->beginResponse(200, "text/html", out);
  response->addHeader("Cache-Control", "no-cache, no-store, must-revalidate");
  request->send(response);
}

void handlerSwitchGpio(AsyncWebServerRequest *request) {
  int channel = 0;
  int val = 0;
  int timer = 0;
  for (uint8_t i = 0; i < request->args(); i++) {
    if (request->argName(i) == "channel") {
      channel = atoi(request->arg(i).c_str());
      Serial.print("switch ");
      Serial.println(request->arg(i).c_str());
    }
    if (request->argName(i) == "val") {
      val = atoi(request->arg(i).c_str());
      Serial.print("new status ");
      Serial.println(request->arg(i).c_str());
    }
    if (request->argName(i) == "timer") {
      timer = atoi(request->arg(i).c_str());
      Serial.print("timer ");
      Serial.println(request->arg(i).c_str());
    }
  }
  if (channel >= 0 && channel < numChannels)
    switchGpio(channel, val, timer);
  handlerGetData(request);
}

void switchGpio(int channel, int val, int timer) {
  digitalWrite(channel2gpio[channel], relayLevel(channel, val > 0));
  gpio_status[channel] = val;
  gpio_timer[channel] = timer;
}

void handlerGetData(AsyncWebServerRequest *request) {
//  webui.send(200, "text/json",
//             "{\"switch0\":" + (String)gpio_status[0] + ",\"switch1\":" + (String)gpio_status[1] + ",\"switch2\":" + (String)gpio_status[2] + ",\"switch3\":" + (String)gpio_status[3] + ",\"switch4\":" + (String)gpio_status[4] + ",\"switch5\":" + (String)gpio_status[5] + ",\"switch6\":" + (String)gpio_status[6] + ",\"switch7\":" + (String)gpio_status[7] + ",\"switch8\":" + (String)gpio_status[8] + ",\"switch9\":" + (String)gpio_status[9] + ",\"switch10\":" + (String)gpio_status[10] + ",\"switch11\":" + (String)gpio_status[11] + ",\"switch12\":" + (String)gpio_status[12] + ",\"switch13\":" + (String)gpio_status[13] + ",\"switch14\":" + (String)gpio_status[14] + ",\"switch15\":" + (String)gpio_status[15] + "}");
  String json = switchJson();
//  Serial.println(json);
  AsyncWebServerResponse *response = request->beginResponse(200, "application/json", json);
  response->addHeader("Cache-Control", "no-cache, no-store, must-revalidate");
  response->addHeader("Pragma", "no-cache");
  response->addHeader("Connection", "close");
  request->send(response);
}

// Relay setup page: start from a template, then change GPIO and polarity per
// channel; saved in the config, applied after a restart.
static const char relaySetupScript[] PROGMEM = R"====(<script>
(function () {
  var f = document.getElementById('rf'), n = f.n, tpl = document.getElementById('tpl');
  var T = JSON.parse(document.getElementById('tpls').textContent);
  function rows() {
    var c = Math.max(1, Math.min(16, parseInt(n.value, 10) || 1));
    for (var i = 0; i < 16; i++) document.getElementById('r' + i).style.display = i < c ? '' : 'none';
  }
  document.getElementById('fill').addEventListener('click', function () {
    var t = T[tpl.selectedIndex];
    n.value = t.g.length;
    for (var i = 0; i < t.g.length; i++) { f['g' + i].value = t.g[i]; f['h' + i].checked = (t.h >> i) & 1; }
    rows();
    document.getElementById('fillst').textContent = 'Filled in from ' + t.name + '. Not saved yet.';
  });
  n.addEventListener('input', rows);
})();
</script>)====";

void handleRelaySetupForm(AsyncWebServerRequest *request) {
  String out = webui.pageStart("Relay setup", "/relaySetup");
  out += "<form method='POST' action='/relaySetup' class='card wide' id='rf' "
         "onsubmit=\"return confirm('Switch all channels off, save this mapping and restart?')\"><h2>Relay setup</h2>";
  out += "<p class='hint'>Now: " + String(board->name) + ". A wrong mapping switches the wrong valves.</p>";
  out += "<div class='cols'><div class='field'><label for='tpl'>Start from a template</label><select id='tpl'>";
  String tpls = "[";
  for (size_t t = 0; t < RELAY_BOARD_COUNT; t++) {
    const RelayBoard &r = relayBoards[t];
    out += "<option" + String(strcmp(r.id, board->id) == 0 ? " selected" : "") + ">" + r.name + "</option>";
    tpls += String(t ? "," : "") + "{\"name\":\"" + r.name + "\",\"h\":" + String(r.activeHigh) + ",\"g\":[";
    for (int i = 0; i < r.channels; i++) tpls += String(i ? "," : "") + String(r.gpio[i]);
    tpls += "]}";
  }
  tpls += "]";
  out += "</select><div class='btns'><button class='btn' type='button' id='fill'>Fill in</button><span class='hint' id='fillst' role='status'></span></div></div>";
  out += "<div class='field'><label for='n'>Channels</label><input type='number' id='n' name='n' min='1' max='16' value='" + String(numChannels) + "'></div></div>";
  out += "<div class='scroll'><table><thead><tr><th>Channel</th><th>GPIO</th><th>On at HIGH</th></tr></thead><tbody>";
  for (int i = 0; i < GPIO_MAX; i++) {
    String n = String(i);
    int pin = i < numChannels ? channel2gpio[i] : -1;
    out += "<tr id='r" + n + "'" + String(i < numChannels ? "" : " style='display:none'") + "><td>" + n + "</td><td><select name='g" + n
           + "' aria-label='GPIO of channel " + n + "'>";
    if (pin < 0) out += "<option value='' selected>–</option>";
    for (uint8_t p : relayPins) out += "<option" + String(p == pin ? " selected" : "") + ">" + String(p) + "</option>";
    out += "</select></td><td><input type='checkbox' name='h" + n + "' aria-label='Channel " + n + " is on at HIGH'"
           + String(i < numChannels && ((board->activeHigh >> i) & 1) ? " checked" : "") + "></td></tr>";
  }
  out += "</tbody></table></div>";
  out += "<p class='hint'>Only GPIOs that can drive a relay are offered (no flash, UART or input-only pins). Saving switches all channels off and restarts the device.</p>";
  out += "<div class='btns'><input type='submit' value='Save and restart'><a class='btn' href='/'>Cancel</a></div></form>";
  out += "<script type='application/json' id='tpls'>" + tpls + "</script>";
  out += relaySetupScript;
  out += webui.pageEnd();
  AsyncWebServerResponse *response = request->beginResponse(200, "text/html", out);
  response->addHeader("Cache-Control", "no-cache, no-store, must-revalidate");
  request->send(response);
}

void handleRelaySetup(AsyncWebServerRequest *request) {
  RelayBoard b = {};
  b.channels = request->hasArg("n") ? request->arg("n").toInt() : 0;
  String err;
  if (b.channels < 1 || b.channels > GPIO_MAX) err = "The number of channels must be 1 to 16.";
  for (int i = 0; err.length() == 0 && i < b.channels; i++) {
    String g = request->arg("g" + String(i));
    if (g.length() == 0) { err = "Channel " + String(i) + " has no GPIO."; break; }
    b.gpio[i] = g.toInt();
    if (request->hasArg("h" + String(i))) b.activeHigh |= 1u << i;
  }
  if (err.length() == 0) err = checkMapping(b);

  String out = webui.pageStart("Relay setup", "/relaySetup");
  if (err.length()) {
    out += "<section class='card'><h2>Not saved</h2><p>" + webui.htmlEscape(err) + "</p>"
           "<div class='btns'><a class='btn' href='/relaySetup'>Back</a></div></section>";
  } else {
    for (int i = 0; i < numChannels; i++) {   // all off with the old mapping
      digitalWrite(channel2gpio[i], relayLevel(i, false));
      gpio_status[i] = 0;
      gpio_timer[i] = 0;
    }
    nameMapping(b);
    cur = b;
    webui.saveConfig();
    log_i("Relay mapping saved (%s, %d channels), restarting.", cur.id, cur.channels);
    out += "<section class='card'><h2>Saved</h2><p>" + String(cur.name) + " with " + String(cur.channels)
           + " channels saved. All channels are off; the device restarts now.</p>"
           "<div class='btns'><a class='btn' href='/'>Switches</a></div></section>";
    restartAt = millis() + 1000;
    if (!restartAt) restartAt = 1;
  }
  out += webui.pageEnd();
  AsyncWebServerResponse *response = request->beginResponse(200, "text/html", out);
  response->addHeader("Cache-Control", "no-cache, no-store, must-revalidate");
  request->send(response);
}

void loadConfigJsonCB(JsonDocument &doc, int firmwareMinor, int firmwareMajor) {
  if (!mappingFromConfig(doc, cur)) useTemplate(RELAY_BOARD_DEFAULT);
  board = &cur;
}

void saveConfigJsonCB(JsonDocument &doc) {
  // before the mapping is known (a config migrated from the old binary
  // format is saved inside webui.setup()) store the build's default template
  if (board == NULL) { useTemplate(RELAY_BOARD_DEFAULT); board = &cur; }
  doc["board"] = cur.id;
  JsonArray g = doc["gpio"].to<JsonArray>();
  for (int i = 0; i < cur.channels; i++) g.add(cur.gpio[i]);
  doc["ahi"] = cur.activeHigh;
}

