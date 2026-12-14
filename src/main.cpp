// Internetradio voor ESP32-2432S028 ("Cheap Yellow Display")
// RU: Интернет-радио для ESP32-2432S028 («Cheap Yellow Display»)
// Touch: vorige / volgende zender, volume - / +.  Web: zenderlijst beheren.
// RU: Сенсор: предыдущая / следующая станция, громкость - / +. Веб: управление списком станций.
#include <Arduino.h>
#include <WiFi.h>
#include <WebServer.h>
#include <LittleFS.h>
#include <ArduinoJson.h>
#include <Preferences.h>
#include <vector>
#include <SPI.h>
#include <TFT_eSPI.h>
#include <XPT2046_Touchscreen.h>
#include <AudioFileSourceICYStream.h>
#include <AudioFileSourceBuffer.h>
#include <AudioGeneratorMP3.h>
#include <AudioOutputI2S.h>

// ---------- Instellingen ----------
// RU: ---------- Настройки ----------
#define WIFI_SSID "JOUW_WIFI"          // RU: имя вашей Wi-Fi сети
#define WIFI_PASS "JOUW_WACHTWOORD"    // RU: пароль от Wi-Fi

// 1 = ingebouwde speaker (GPIO26), 0 = externe I2S-DAC (bv. MAX98357A)
// RU: 1 = встроенный динамик (GPIO26), 0 = внешний I2S-ЦАП (например, MAX98357A)
#define USE_INTERNAL_DAC 1
// Pinnen enkel bij externe DAC (controleer of ze vrij zijn)
// RU: Пины нужны только для внешнего ЦАП (проверьте, что они свободны)
#define I2S_BCLK 27
#define I2S_LRC  22
#define I2S_DOUT 4
// Luidste stand; de interne DAC kan hierbij gaan vervormen
// RU: Максимальное усиление; встроенный ЦАП может искажать звук на максимуме
#define MAX_GAIN 1.5f
// Aantal volumestappen (0..20)
// RU: Количество ступеней громкости (0..20)
#define MAX_VOL  20

// Touch (aparte SPI-bus op de CYD)
// RU: Сенсор (отдельная шина SPI на плате CYD)
#define T_CLK 25
#define T_MISO 39
#define T_MOSI 32
#define T_CS 33
#define T_IRQ 36

// ---------- Globals ----------
// RU: ---------- Глобальные переменные ----------
struct Station { String name; String url; };   // RU: станция: название и URL потока
std::vector<Station> stations;                 // RU: список станций
SemaphoreHandle_t mtx;                         // RU: мьютекс — защита списка между ядрами
Preferences prefs;                             // RU: энергонезависимые настройки (станция, громкость)
TFT_eSPI tft;                                  // RU: дисплей
SPIClass touchSPI(VSPI);                       // RU: отдельная шина SPI для тачскрина
XPT2046_Touchscreen ts(T_CS, T_IRQ);           // RU: контроллер сенсора
WebServer server(80);                          // RU: веб-сервер на порту 80

AudioGeneratorMP3 *mp3 = nullptr;              // RU: MP3-декодер
AudioFileSourceICYStream *file = nullptr;      // RU: источник — ICY/HTTP-поток
AudioFileSourceBuffer *buff = nullptr;         // RU: буфер потока
AudioOutputI2S *out = nullptr;                 // RU: аудиовыход (ЦАП / I2S)

volatile int curStation = 0;        // RU: номер текущей станции
volatile int pendingStation = -1;   // RU: станция, которую нужно запустить (-1 = нет)
volatile int volume = 10;           // RU: текущая громкость
volatile bool dirty = true;         // RU: нужно перерисовать экран
volatile bool prefDirty = false;    // RU: настройки нужно сохранить
uint32_t prefTime = 0;              // RU: время последнего изменения настроек
uint32_t retryAt = 0;               // RU: когда повторить подключение (мс)
char streamTitle[96] = "";          // RU: название трека из метаданных потока
char statusTxt[48] = "";            // RU: строка статуса

// Status instellen en scherm laten vernieuwen
// RU: Установить статус и запросить перерисовку экрана
void setStatus(const char *s) { strlcpy(statusTxt, s, sizeof(statusTxt)); dirty = true; }

// ---------- Zenderlijst ----------
// RU: ---------- Список станций ----------

// Zenderlijst opslaan in LittleFS als JSON
// RU: Сохранить список станций в LittleFS в формате JSON
void saveStations() {
  JsonDocument doc;
  JsonArray a = doc.to<JsonArray>();
  for (auto &s : stations) { JsonObject o = a.add<JsonObject>(); o["n"] = s.name; o["u"] = s.url; }
  File f = LittleFS.open("/stations.json", "w");
  if (f) { serializeJson(doc, f); f.close(); }
}

// Zenderlijst laden; bij lege lijst standaardzenders aanmaken
// RU: Загрузить список станций; если список пуст — создать станции по умолчанию
void loadStations() {
  stations.clear();
  File f = LittleFS.open("/stations.json", "r");
  if (f) {
    JsonDocument doc;
    if (!deserializeJson(doc, f)) {
      for (JsonObject o : doc.as<JsonArray>()) stations.push_back({o["n"].as<String>(), o["u"].as<String>()});
    }
    f.close();
  }
  if (stations.empty()) {  // voorbeelden: controleer of deze URL's nog werken
                           // RU: примеры — проверьте, что эти URL ещё работают
    stations.push_back({"Radio 1", "http://icecast.vrtcdn.be/radio1-high.mp3"});
    stations.push_back({"Studio Brussel", "http://icecast.vrtcdn.be/stubru-high.mp3"});
    saveStations();
  }
}

// Aantal zenders (thread-veilig)
// RU: Количество станций (потокобезопасно)
int stationCount() { xSemaphoreTake(mtx, portMAX_DELAY); int n = stations.size(); xSemaphoreGive(mtx); return n; }

// ---------- Audio (draait in loop() op core 1) ----------
// RU: ---------- Аудио (работает в loop() на ядре 1) ----------

// Callback voor streammetadata: bewaart de huidige titel
// RU: Колбэк метаданных потока: сохраняет текущее название трека
void metaCB(void *, const char *type, bool, const char *str) {
  if (strncmp(type, "StreamTitle", 11) == 0) { strlcpy(streamTitle, str, sizeof(streamTitle)); dirty = true; }
}

// Volume (0..MAX_VOL) omzetten naar gain
// RU: Перевести громкость (0..MAX_VOL) в коэффициент усиления
void applyVolume() { if (out) out->SetGain(volume * MAX_GAIN / MAX_VOL); }

// Afspelen stoppen en alle objecten opruimen
// RU: Остановить воспроизведение и освободить все объекты
void stopAudio() {
  if (mp3) { mp3->stop(); delete mp3; mp3 = nullptr; }
  if (buff) { delete buff; buff = nullptr; }
  if (file) { delete file; file = nullptr; }
}

// Zender met index idx starten
// RU: Запустить станцию с индексом idx
void startStation(int idx) {
  String url;
  xSemaphoreTake(mtx, portMAX_DELAY);
  if (idx >= 0 && idx < (int)stations.size()) url = stations[idx].url;
  xSemaphoreGive(mtx);
  if (url.isEmpty()) return;
  stopAudio();
  streamTitle[0] = 0;
  setStatus("Verbinden...");
  file = new AudioFileSourceICYStream(url.c_str());          // RU: подключение к потоку
  file->RegisterMetadataCB(metaCB, nullptr);                 // RU: подписка на метаданные
  buff = new AudioFileSourceBuffer(file, 20000);             // RU: буфер ~20 КБ против прерываний звука
  mp3 = new AudioGeneratorMP3();
  if (mp3->begin(buff, out)) { setStatus("Speelt"); retryAt = 0; }
  else { stopAudio(); setStatus("Kan zender niet openen"); retryAt = millis() + 8000; }  // RU: ошибка — повтор через 8 с
}

// ---------- Scherm ----------
// RU: ---------- Экран ----------

// Tekst inkorten tot hij in maxw pixels past
// RU: Обрезать текст, чтобы он поместился в maxw пикселей
String fit(String s, int font, int maxw) {
  while (s.length() && tft.textWidth(s, font) > maxw) s.remove(s.length() - 1);
  return s;
}

// Vier knoppen onderaan tekenen: < > - +
// RU: Нарисовать четыре кнопки внизу: < > - +
void drawButtons() {
  const char *lbl[4] = {"<", ">", "-", "+"};
  for (int i = 0; i < 4; i++) {
    tft.fillRoundRect(i * 80 + 4, 165, 72, 70, 8, i < 2 ? TFT_NAVY : TFT_DARKGREEN);
    tft.setTextColor(TFT_WHITE);
    tft.setTextDatum(MC_DATUM);
    tft.drawString(lbl[i], i * 80 + 40, 200, 4);
  }
}

// Bovenste deel van het scherm tekenen (zender, titel, status, volumebalk)
// RU: Перерисовать верхнюю часть экрана (станция, трек, статус, полоса громкости)
void draw() {
  dirty = false;
  String name = "-";
  int n, cur = curStation;
  xSemaphoreTake(mtx, portMAX_DELAY);
  n = stations.size();
  if (cur < n) name = stations[cur].name;
  xSemaphoreGive(mtx);
  char title[96]; strlcpy(title, streamTitle, sizeof(title));

  tft.fillRect(0, 0, 320, 160, TFT_BLACK);
  tft.setTextDatum(TL_DATUM);
  tft.setTextColor(TFT_DARKGREY, TFT_BLACK);
  tft.drawString(String(cur + 1) + "/" + String(n) + "   " + WiFi.localIP().toString(), 8, 6, 2);  // RU: номер станции и IP-адрес
  tft.setTextColor(TFT_WHITE, TFT_BLACK);
  tft.drawString(fit(name, 4, 304), 8, 30, 4);        // RU: название станции
  tft.setTextColor(TFT_YELLOW, TFT_BLACK);
  tft.drawString(fit(title, 2, 304), 8, 70, 2);       // RU: название трека
  tft.setTextColor(TFT_CYAN, TFT_BLACK);
  tft.drawString(fit(statusTxt, 2, 304), 8, 95, 2);   // RU: статус
  tft.drawRect(8, 128, 304, 18, TFT_WHITE);           // RU: рамка полосы громкости
  tft.fillRect(10, 130, (300 * volume) / MAX_VOL, 14, TFT_GREEN);  // RU: заполнение по громкости
}

// Zender wisselen (delta = +1 volgende, -1 vorige), met wrap-around
// RU: Сменить станцию (delta = +1 следующая, -1 предыдущая) с переходом по кругу
void changeStation(int delta) {
  int n = stationCount();
  if (!n) return;
  curStation = (curStation + delta + n) % n;
  pendingStation = curStation;                 // RU: audio-цикл запустит станцию
  prefDirty = true; prefTime = millis();
  dirty = true;
}

// Volume aanpassen en direct toepassen
// RU: Изменить громкость и сразу применить
void changeVolume(int delta) {
  volume = constrain(volume + delta, 0, MAX_VOL);
  applyVolume();
  prefDirty = true; prefTime = millis();
  dirty = true;
}

// Aanraking uitlezen en knop bepalen
// RU: Прочитать касание и определить нажатую кнопку
void handleTouch() {
  static uint32_t last = 0;
  if (!ts.tirqTouched() || !ts.touched()) return;
  if (millis() - last < 220) return;           // RU: защита от дребезга / повторов
  TS_Point p = ts.getPoint();
  // Ruwe waarden omzetten naar schermcoördinaten (indien nodig kalibreren)
  // RU: Перевод сырых значений в координаты экрана (при необходимости откалибруйте)
  int x = map(p.x, 200, 3700, 0, 320);
  int y = map(p.y, 240, 3800, 0, 240);
  last = millis();
  if (y < 160) return;                          // RU: кнопки только в нижней части
  switch (constrain(x / 80, 0, 3)) {            // RU: 4 колонки по 80 пикселей
    case 0: changeStation(-1); break;
    case 1: changeStation(+1); break;
    case 2: changeVolume(-1); break;
    case 3: changeVolume(+1); break;
  }
}

// ---------- Webinterface ----------
// RU: ---------- Веб-интерфейс ----------
// HTML-pagina staat in flash (PROGMEM)
// RU: HTML-страница хранится во flash-памяти (PROGMEM)
const char PAGE[] PROGMEM = R"HTML(<!doctype html><html lang=nl><meta charset=utf-8>
<meta name=viewport content="width=device-width,initial-scale=1"><title>Webradio</title>
<style>body{font-family:system-ui,sans-serif;max-width:720px;margin:1rem auto;padding:0 1rem}
.r{display:flex;gap:.4rem;margin:.4rem 0}.r input{padding:.4rem}.r input:first-child{flex:1}.r input:nth-child(2){flex:2}
button{padding:.4rem .7rem;cursor:pointer}.on{background:#cfc}</style>
<h2>Webradio – zenders</h2>
<div>Volume: <input type=range id=vol min=0 max=20 oninput="fetch('/api/vol?v='+this.value)"></div>
<div id=l></div>
<p><button onclick="S.push({n:'',u:''});R()">+ Zender toevoegen</button>
<button onclick=save()><b>Opslaan</b></button> <span id=m></span></p>
<script>
let S=[],C=0;
async function load(){const d=await(await fetch('/api/stations')).json();S=d.stations;C=d.current;vol.value=d.volume;R()}
function R(){l.innerHTML='';S.forEach((s,i)=>{const r=document.createElement('div');r.className='r'+(i==C?' on':'');
r.innerHTML='<input placeholder=Naam><input placeholder="http://...mp3"><button>▶</button><button>✕</button>';
const[a,b,p,x]=r.children;a.value=s.n;b.value=s.u;a.oninput=()=>s.n=a.value;b.oninput=()=>s.u=b.value;
p.onclick=async()=>{await save();fetch('/api/play?i='+i).then(()=>{C=i;R()})};x.onclick=()=>{S.splice(i,1);R()};l.append(r)})}
async function save(){const r=await fetch('/api/stations',{method:'POST',body:JSON.stringify(S.filter(s=>s.u))});
m.textContent=r.ok?'Opgeslagen ✔':'Fout bij opslaan';setTimeout(()=>m.textContent='',2500)}
load()
</script></html>)HTML";

// API-routes registreren en server starten
// RU: Зарегистрировать маршруты API и запустить сервер
void setupWeb() {
  // Hoofdpagina
  // RU: Главная страница
  server.on("/", HTTP_GET, [] { server.send_P(200, "text/html", PAGE); });

  // Lijst + huidige zender + volume als JSON teruggeven
  // RU: Вернуть список станций, текущую станцию и громкость в JSON
  server.on("/api/stations", HTTP_GET, [] {
    JsonDocument doc;
    doc["current"] = (int)curStation;
    doc["volume"] = (int)volume;
    JsonArray a = doc["stations"].to<JsonArray>();
    xSemaphoreTake(mtx, portMAX_DELAY);
    for (auto &s : stations) { JsonObject o = a.add<JsonObject>(); o["n"] = s.name; o["u"] = s.url; }
    xSemaphoreGive(mtx);
    String body; serializeJson(doc, body);
    server.send(200, "application/json", body);
  });

  // Nieuwe lijst ontvangen, valideren en opslaan (enkel http://)
  // RU: Принять новый список, проверить и сохранить (только http://)
  server.on("/api/stations", HTTP_POST, [] {
    JsonDocument doc;
    if (deserializeJson(doc, server.arg("plain")) || !doc.is<JsonArray>()) { server.send(400, "text/plain", "bad json"); return; }
    std::vector<Station> n;
    for (JsonObject o : doc.as<JsonArray>()) {
      String u = o["u"].as<String>(), nm = o["n"].as<String>();
      if (u.startsWith("http://")) n.push_back({nm.isEmpty() ? u : nm, u});   // RU: пустое имя → используем URL
    }
    if (n.empty()) { server.send(400, "text/plain", "geen geldige zenders (enkel http://)"); return; }
    xSemaphoreTake(mtx, portMAX_DELAY);
    stations = n;
    if (curStation >= (int)stations.size()) curStation = 0;   // RU: индекс вышел за пределы — сброс на 0
    saveStations();
    xSemaphoreGive(mtx);
    dirty = true;
    server.send(200, "text/plain", "ok");
  });

  // Zender direct afspelen: /api/play?i=N
  // RU: Сразу включить станцию: /api/play?i=N
  server.on("/api/play", HTTP_GET, [] {
    int i = server.arg("i").toInt();
    if (i >= 0 && i < stationCount()) { curStation = i; pendingStation = i; prefDirty = true; prefTime = millis(); dirty = true; }
    server.send(200, "text/plain", "ok");
  });

  // Volume instellen: /api/vol?v=N
  // RU: Установить громкость: /api/vol?v=N
  server.on("/api/vol", HTTP_GET, [] {
    volume = constrain(server.arg("v").toInt(), 0, MAX_VOL);
    applyVolume(); prefDirty = true; prefTime = millis(); dirty = true;
    server.send(200, "text/plain", "ok");
  });

  server.begin();
}

// UI + web draaien op core 0 zodat de audio op core 1 niet hapert
// RU: UI и веб работают на ядре 0, чтобы звук на ядре 1 не прерывался
void uiTask(void *) {
  for (;;) {
    server.handleClient();      // RU: обработка веб-запросов
    handleTouch();              // RU: обработка касаний
    if (dirty) draw();          // RU: перерисовка при изменениях
    // Flash sparen: pas opslaan na 3 s rust
    // RU: Беречь flash: сохранять только через 3 с после последнего изменения
    if (prefDirty && millis() - prefTime > 3000) {
      prefs.putInt("st", curStation); prefs.putInt("vol", volume); prefDirty = false;
    }
    vTaskDelay(pdMS_TO_TICKS(10));
  }
}

// RU: Инициализация
void setup() {
  Serial.begin(115200);
  mtx = xSemaphoreCreateMutex();

  // Scherm, achtergrondverlichting en touch initialiseren
  // RU: Инициализация дисплея, подсветки и сенсора
  tft.init(); tft.setRotation(1); tft.fillScreen(TFT_BLACK);
  pinMode(21, OUTPUT); digitalWrite(21, HIGH);
  touchSPI.begin(T_CLK, T_MISO, T_MOSI, T_CS);
  ts.begin(touchSPI); ts.setRotation(1);

  // Bestandssysteem, zenderlijst en bewaarde instellingen laden
  // RU: Загрузка файловой системы, списка станций и сохранённых настроек
  LittleFS.begin(true);
  loadStations();
  prefs.begin("radio", false);
  curStation = prefs.getInt("st", 0); if (curStation >= stationCount()) curStation = 0;
  volume = constrain(prefs.getInt("vol", 10), 0, MAX_VOL);

  // WiFi verbinden (zonder power-save voor stabiele streams)
  // RU: Подключение к Wi-Fi (без энергосбережения — для стабильного потока)
  tft.setTextColor(TFT_WHITE); tft.drawString("WiFi verbinden...", 10, 10, 4);
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  while (WiFi.status() != WL_CONNECTED) delay(300);
  Serial.println(WiFi.localIP());

  // Audio-uitgang kiezen: interne DAC of externe I2S
  // RU: Выбор аудиовыхода: встроенный ЦАП или внешний I2S
#if USE_INTERNAL_DAC
  out = new AudioOutputI2S(0, AudioOutputI2S::INTERNAL_DAC);
#else
  out = new AudioOutputI2S();
  out->SetPinout(I2S_BCLK, I2S_LRC, I2S_DOUT);
#endif
  out->SetOutputModeMono(true);   // RU: моно — один динамик
  applyVolume();

  tft.fillScreen(TFT_BLACK);
  drawButtons();
  setupWeb();
  // RU: Запуск задачи UI/веб на ядре 0
  xTaskCreatePinnedToCore(uiTask, "ui", 10240, nullptr, 1, nullptr, 0);
  pendingStation = curStation;    // RU: автозапуск последней станции
}

// Hoofdlus: audio-afhandeling
// RU: Главный цикл: обработка аудио
void loop() {
  // Nieuwe zender starten als er een verzoek is
  // RU: Запустить новую станцию, если есть запрос
  if (pendingStation >= 0) { int i = pendingStation; pendingStation = -1; startStation(i); }

  if (mp3 && mp3->isRunning()) {
    // Stream verbroken? Stoppen en over 5 s opnieuw proberen
    // RU: Поток оборвался? Останавливаем и пробуем снова через 5 с
    if (!mp3->loop()) { stopAudio(); setStatus("Verbinding verbroken"); retryAt = millis() + 5000; }
  } else if (retryAt && millis() > retryAt) {
    retryAt = 0; pendingStation = curStation;   // automatisch opnieuw proberen / RU: автоматический повтор
  }
}
