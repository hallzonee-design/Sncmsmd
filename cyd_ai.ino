// CYD (ESP32-2432S028R) + Groq: чат с клавиатурой и анимации от нейросети
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <SPI.h>
#include <TFT_eSPI.h>
#include <U8g2_for_TFT_eSPI.h>
#include <XPT2046_Touchscreen.h>
#include "secrets.h"

#define MODEL "openai/gpt-oss-120b"
#define BAND 60
#define MAX_OBJ 60
#define HIST 6

TFT_eSPI tft;
TFT_eSprite spr(&tft);
U8g2_for_TFT_eSPI txt, stxt;
SPIClass touchSPI(VSPI);
XPT2046_Touchscreen ts(33, 36);

struct Obj {
  char type;
  float x, y, w, h, r, x2, y2, x3, y3, vx, vy, grav, orb, os, pulse, blink, phase;
  bool wrap;
  uint16_t color;
  String text;
};
Obj objs[MAX_OBJ];
int nObj = 0;
uint16_t sceneBg = 0;

String input, answer = "Напишите что-нибудь. Например: нарисуй снегопад";
String hRole[HIST], hText[HIST];
int hN = 0, page = 0, layout = 0;  // 0 RU, 1 EN, 2 цифры

const char* ROWS[3][3] = {
  {"йцукенгшщзхъ", "фывапролджэ", "ячсмитьбю"},
  {"qwertyuiop", "asdfghjkl", "zxcvbnm"},
  {"1234567890", "-+*/=()!?:", ",;\"'@#%"}
};

int charLen(const char* p) {
  uint8_t c = *p;
  return c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : 4;
}
int countChars(const char* s) {
  int n = 0;
  while (*s) { s += charLen(s); n++; }
  return n;
}
uint16_t hexColor(const char* s, uint16_t def) {
  if (!s || s[0] != '#' || strlen(s) != 7) return def;
  long v = strtol(s + 1, nullptr, 16);
  return tft.color565(v >> 16, (v >> 8) & 255, v & 255);
}

// ---------- экран ----------
void say(int x, int y, const String& s, uint16_t fg) {
  txt.setForegroundColor(fg);
  txt.drawUTF8(x, y, s.c_str());
}

void drawAnswer() {
  tft.fillRect(0, 0, 320, 118, TFT_BLACK);
  String line;
  int n = 0, row = 0, first = page * 9;
  const char* p = answer.c_str();
  auto flush = [&]() {
    if (row >= first && row < first + 9) say(3, 12 + (row - first) * 13, line, TFT_WHITE);
    row++; line = ""; n = 0;
  };
  while (*p) {
    int l = charLen(p);
    if (*p == '\n') { flush(); p++; continue; }
    for (int i = 0; i < l && *p; i++) line += *p++;
    if (++n >= 52) flush();
  }
  if (n) flush();
  if (row > first + 9) say(300, 116, ">>", TFT_YELLOW);
  if (first >= row && page > 0) { page = 0; drawAnswer(); }
}

void drawInput() {
  tft.fillRect(0, 119, 320, 20, 0x2104);
  const char* p = input.c_str();
  for (int skip = countChars(p) - 50; skip > 0; skip--) p += charLen(p);
  say(4, 133, String(p) + "_", TFT_GREEN);
}

void key(int x, int y, int w, const String& label) {
  tft.drawRect(x, y, w, 25, TFT_DARKGREY);
  say(x + (w - countChars(label.c_str()) * 6) / 2, y + 17, label, TFT_WHITE);
}

void drawKeys() {
  tft.fillRect(0, 140, 320, 100, TFT_BLACK);
  for (int r = 0; r < 3; r++) {
    const char* p = ROWS[layout][r];
    int n = countChars(p), w = 320 / (r == 2 ? n + 1 : n);
    for (int i = 0; i < n; i++) {
      int l = charLen(p);
      char c[5] = {0};
      memcpy(c, p, l);
      p += l;
      key(i * w, 140 + r * 25, w, c);
    }
    if (r == 2) key(n * w, 190, 320 - n * w, "<-");
  }
  key(0, 215, 50, layout == 0 ? "EN" : "RU");
  key(50, 215, 40, "123");
  key(90, 215, 130, "пробел");
  key(220, 215, 30, ".");
  key(250, 215, 70, "ОТПР");
}

void redraw() {
  tft.fillScreen(TFT_BLACK);
  drawAnswer(); drawInput(); drawKeys();
}

bool touched(int& x, int& y) {
  if (!ts.touched()) return false;
  TS_Point p = ts.getPoint();
  x = constrain(map(p.x, 200, 3700, 0, 319), 0, 319);
  y = constrain(map(p.y, 240, 3800, 0, 239), 0, 239);
  return true;
}
void waitRelease() {
  while (ts.touched()) delay(10);
  delay(30);
}

// ---------- сеть ----------
bool wifiOn() {
  if (WiFi.status() == WL_CONNECTED) return true;
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  for (int i = 0; i < 40 && WiFi.status() != WL_CONNECTED; i++) delay(500);
  return WiFi.status() == WL_CONNECTED;
}

String reason(int code) {
  if (code == 401) return "401: неверный ключ Groq.";
  if (code == 403) return "403: доступ закрыт (IP/страна или права на модель).";
  if (code == 429) return "429: лимит запросов, подождите минуту.";
  if (code < 0) return "Нет соединения (" + String(code) + "). Проверьте Wi-Fi и интернет.";
  return "Ошибка " + String(code);
}

// body == "" -> GET (проверка ключа)
int request(const String& url, const String& body, String& out) {
  if (!wifiOn()) return -100;
  int code = -1;
  for (int attempt = 0; attempt < 3; attempt++) {
    WiFiClientSecure client;
    client.setInsecure();  // сертификат сервера не проверяется
    HTTPClient http;
    http.setConnectTimeout(15000);
    http.setTimeout(45000);
    if (http.begin(client, url)) {
      http.addHeader("Authorization", String("Bearer ") + GROQ_KEY);
      if (body.length()) {
        http.addHeader("Content-Type", "application/json");
        code = http.POST(body);
      } else code = http.GET();
      if (code > 0 && body.length()) out = http.getString();
      http.end();
    }
    // повторяем только если соединиться не удалось
    if (code != HTTPC_ERROR_CONNECTION_REFUSED) break;
    delay(2000);
  }
  return code;
}

const char* SYSTEM_PROMPT =
  "Ты помощник на маленьком устройстве с экраном 320x240. Отвечай кратко, по-русски. "
  "Ответ всегда один JSON-объект: {\"say\":\"текст ответа\"}. Если просят нарисовать или анимировать, добавь "
  "\"scene\":{\"bg\":\"#000000\",\"objects\":[...]}. Объект: t = circle|rect|line|tri|text, c = \"#RRGGBB\", "
  "x,y (центр круга, угол прямоугольника, начало линии), r (круг), w,h (прямоугольник), x2,y2 (линия, треугольник), "
  "x3,y3 (треугольник), s (строка для text). Движение, по желанию: vx,vy (пикс/сек), g (гравитация), "
  "wrap (true: уходит за край и появляется с другой стороны, иначе отскок), orb (радиус орбиты вокруг x,y), "
  "os (рад/сек), phase (рад), pulse (0..1, пульсация размера), blink (раз в секунду), "
  "n (число копий в случайных местах, для снега, звезд). Не больше 20 объектов, всего копий до 60.";

void addScene(JsonObject scene) {
  nObj = 0;
  sceneBg = hexColor(scene["bg"] | "#000000", TFT_BLACK);
  for (JsonObject o : scene["objects"].as<JsonArray>()) {
    int copies = constrain((int)(o["n"] | 1), 1, MAX_OBJ);
    for (int k = 0; k < copies && nObj < MAX_OBJ; k++) {
      Obj& b = objs[nObj++];
      const char* t = o["t"] | "circle";
      b.type = !strcmp(t, "rect") ? 'r' : !strcmp(t, "line") ? 'l' :
               !strcmp(t, "tri") ? 't' : !strcmp(t, "text") ? 's' : 'c';
      b.x = o["x"] | 160.0f; b.y = o["y"] | 120.0f;
      b.w = o["w"] | 20.0f;  b.h = o["h"] | 20.0f;  b.r = o["r"] | 5.0f;
      b.x2 = o["x2"] | b.x;  b.y2 = o["y2"] | b.y;
      b.x3 = o["x3"] | b.x;  b.y3 = o["y3"] | b.y;
      b.vx = o["vx"] | 0.0f; b.vy = o["vy"] | 0.0f; b.grav = o["g"] | 0.0f;
      b.orb = o["orb"] | 0.0f; b.os = o["os"] | 1.0f; b.phase = o["phase"] | 0.0f;
      b.pulse = o["pulse"] | 0.0f; b.blink = o["blink"] | 0.0f;
      b.wrap = o["wrap"] | false;
      b.color = hexColor(o["c"] | "#FFFFFF", TFT_WHITE);
      b.text = o["s"] | "";
      if (copies > 1) {
        float nx = random(320), ny = random(240);
        b.x2 += nx - b.x; b.y2 += ny - b.y; b.x3 += nx - b.x; b.y3 += ny - b.y;
        b.x = nx; b.y = ny;
        b.phase += random(628) / 100.0f;
      }
    }
  }
}

void move(float& pos, float& v, float shift, bool wrap, float size) {
  if (wrap) {
    if (pos + shift > size + 10) pos -= size + 20;
    if (pos + shift < -10) pos += size + 20;
  } else if ((pos + shift > size && v > 0) || (pos + shift < 0 && v < 0)) v = -v;
}

void animate() {
  spr.setColorDepth(8);
  if (!spr.createSprite(320, BAND)) { answer += "\n(Не хватило памяти для анимации)"; return; }
  stxt.begin(spr);
  stxt.setFont(u8g2_font_10x20_t_cyrillic);
  stxt.setFontMode(1);
  waitRelease();
  uint32_t start = millis(), last = start;
  while (!ts.touched()) {
    uint32_t now = millis();
    float dt = min((now - last) / 1000.0f, 0.1f), t = (now - start) / 1000.0f;
    last = now;
    for (int i = 0; i < nObj; i++) {
      Obj& o = objs[i];
      o.vy += o.grav * dt;
      float dx = o.vx * dt, dy = o.vy * dt;
      o.x += dx; o.y += dy; o.x2 += dx; o.y2 += dy; o.x3 += dx; o.y3 += dy;
      float ox = o.x, oy = o.y;
      move(o.x, o.vx, 0, o.wrap, 320);
      move(o.y, o.vy, 0, o.wrap, 240);
      o.x2 += o.x - ox; o.x3 += o.x - ox; o.y2 += o.y - oy; o.y3 += o.y - oy;
    }
    for (int top = 0; top < 240; top += BAND) {
      spr.fillSprite(sceneBg);
      for (int i = 0; i < nObj; i++) {
        Obj& o = objs[i];
        if (o.blink > 0 && ((int)(t * o.blink * 2) & 1)) continue;
        float ox = o.orb * cosf(t * o.os + o.phase), oy = o.orb * sinf(t * o.os + o.phase);
        float k = 1 + o.pulse * sinf(t * 4 + o.phase);
        int x = o.x + ox, y = o.y + oy - top;
        int x2 = o.x2 + ox, y2 = o.y2 + oy - top;
        if (o.type == 'c') spr.fillCircle(x, y, constrain((int)(o.r * k), 0, 200), o.color);
        else if (o.type == 'r') spr.fillRect(x, y, constrain((int)(o.w * k), 0, 320), constrain((int)(o.h * k), 0, 240), o.color);
        else if (o.type == 'l') spr.drawLine(x, y, x2, y2, o.color);
        else if (o.type == 't') spr.fillTriangle(x, y, x2, y2, o.x3 + ox, o.y3 + oy - top, o.color);
        else if (y > -20 && y < BAND + 20) {
          stxt.setForegroundColor(o.color);
          stxt.drawUTF8(x, y, o.text.c_str());
        }
      }
      spr.pushSprite(0, top);
    }
    delay(5);
  }
  spr.deleteSprite();
  waitRelease();
}

void remember(const char* role, const String& text) {
  if (hN == HIST) {
    for (int i = 1; i < HIST; i++) { hRole[i - 1] = hRole[i]; hText[i - 1] = hText[i]; }
    hN--;
  }
  hRole[hN] = role; hText[hN] = text; hN++;
}

void ask() {
  String q = input;
  input = ""; page = 0;
  answer = "Думаю...";
  drawAnswer(); drawInput();

  String body;
  {
    JsonDocument req;
    req["model"] = MODEL;
    req["reasoning_effort"] = "low";
    req["include_reasoning"] = false;
    req["max_completion_tokens"] = 3000;
    req["response_format"]["type"] = "json_object";
    JsonArray m = req["messages"].to<JsonArray>();
    JsonObject s = m.add<JsonObject>();
    s["role"] = "system"; s["content"] = SYSTEM_PROMPT;
    for (int i = 0; i < hN; i++) {
      JsonObject h = m.add<JsonObject>();
      h["role"] = hRole[i]; h["content"] = hText[i];
    }
    JsonObject u = m.add<JsonObject>();
    u["role"] = "user"; u["content"] = q;
    serializeJson(req, body);
  }

  String out;
  int code = request("https://api.groq.com/openai/v1/chat/completions", body, out);
  bool scene = false;
  if (code != 200) {
    JsonDocument e;
    deserializeJson(e, out);
    answer = reason(code) + "\n" + (e["error"]["message"] | "");
    input = q;  // чтобы не набирать заново
  } else {
    JsonDocument res, reply;
    if (deserializeJson(res, out)) answer = "Не удалось разобрать ответ сервера.";
    else {
      String content = res["choices"][0]["message"]["content"] | "";
      if (deserializeJson(reply, content)) answer = content;
      else {
        answer = reply["say"] | "Готово";
        if (reply["scene"].is<JsonObject>()) {
          addScene(reply["scene"]);
          scene = nObj > 0;
        }
      }
      remember("user", q);
      remember("assistant", answer);
    }
  }
  if (scene) animate();
  redraw();
}

void setup() {
  Serial.begin(115200);
  tft.init();
  tft.setRotation(1);
  tft.fillScreen(TFT_BLACK);
  pinMode(21, OUTPUT);
  digitalWrite(21, HIGH);
  touchSPI.begin(25, 39, 32, 33);
  ts.begin(touchSPI);
  ts.setRotation(1);
  txt.begin(tft);
  txt.setFont(u8g2_font_6x13_t_cyrillic);
  txt.setFontMode(1);

  say(10, 30, "Подключаюсь к Wi-Fi и проверяю ключ...", TFT_WHITE);
  String dummy;
  int code = request("https://api.groq.com/openai/v1/models", "", dummy);
  if (code == -100) answer = "Wi-Fi не подключился. Нужна сеть 2,4 ГГц, проверьте имя и пароль.";
  else if (code != 200) answer = reason(code);
  redraw();
}

void loop() {
  int x, y;
  if (!touched(x, y)) { delay(10); return; }
  waitRelease();

  if (y < 118) {                       // листать ответ или вернуть анимацию
    if (x < 160 && nObj > 0) { animate(); redraw(); }
    else { page++; drawAnswer(); }
    return;
  }
  if (y < 140) return;

  int r = (y - 140) / 25;
  if (r < 3) {
    const char* p = ROWS[layout][r];
    int n = countChars(p), w = 320 / (r == 2 ? n + 1 : n), i = x / w;
    if (r == 2 && i >= n) {            // стереть символ UTF-8
      int len = input.length();
      if (len) {
        do len--; while (len > 0 && (input[len] & 0xC0) == 0x80);
        input.remove(len);
      }
    } else if (i < n && input.length() < 300) {
      while (i--) p += charLen(p);
      int l = charLen(p);
      for (int k = 0; k < l; k++) input += p[k];
    }
  } else if (x < 50) { layout = layout == 0 ? 1 : 0; drawKeys(); }
  else if (x < 90) { layout = 2; drawKeys(); }
  else if (x < 220) input += ' ';
  else if (x < 250) input += '.';
  else if (input.length()) { ask(); return; }
  drawInput();
}
