// BF RIDERS 날씨 파일 기기 (ESP32-S3 N16R8)
// 10분마다 기상청 API허브 AWS 매분자료(전국 지점)를 받아 aws.json으로 만들고
// GitHub 저장소 gh-pages 브랜치에 덮어써서 GitHub Pages로 나가게 한다.
// 폰(앱)은 이 기기에 붙지 않고 Pages 파일만 받는다.
//
// Arduino IDE 설정: 보드 "ESP32S3 Dev Module" (esp32 by Espressif 3.x)
//   Flash Size 16MB, PSRAM "OPI PSRAM", Partition "16M Flash (3MB APP/9.9MB FATFS)",
//   USB CDC On Boot "Enabled" (시리얼 로그 보려면)
// 다른 라이브러리 설치 필요 없음 (코어 기본 라이브러리만 사용)

#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <ESPmDNS.h>
#include <ArduinoOTA.h>
#include <Preferences.h>
#include <FFat.h>
#include <time.h>
#include <esp_task_wdt.h>
#include <mbedtls/base64.h>
#include "certs.h"

// ---------- 고정 값 ----------
#define FW_VERSION      "1.5.0"
#define LED_PIN         48          // UICPAL ESP32-S3-N16R8 보드 RGB LED
#define BOOT_PIN        0           // BOOT 버튼: 5초 누르면 설정 화면
#define AP_NAME         "BF-WEATHER"
#define HOST_NAME       "bf-weather"
#define MAX_STN         1200        // 지점 번호 0~1199
#define RING_H          24          // 지난 24시간 비 양용 시간 칸
#define WDT_SEC         180
#define STALE_RESTART_S (45 * 60)   // 45분 동안 한 번도 못 올리면 재시작

static const char* KMA_HOST = "https://apihub.kma.go.kr";

// ---------- 설정 (설정 화면에서 넣고 기기에 저장) ----------
Preferences prefs;
String cfgSsid, cfgPass, cfgKma, cfgToken, cfgRepo, cfgBranch, cfgAdminPw, cfgIp;   // cfgIp = "IP 게이트웨이 DNS" (비면 자동 DHCP)

// ---------- 상태 (상태 화면용) ----------
struct Status {
  time_t bootAt = 0, lastOk = 0, lastTry = 0, lastStnOk = 0;
  String lastObs, lastErr;
  int lastStations = 0, okCount = 0, failCount = 0;
} st;

// ---------- 지점 위치 ----------
struct StnPos { float lat, lon; };
StnPos* stnPos = nullptr;            // [MAX_STN], 없으면 lat=0

// ---------- 지난 24시간 비 양 (매시 60분 비 양을 24칸에) ----------
// ringHour[i] = 그 칸이 담은 시각(epoch/3600), ringRn[stn][i] = 비 양 x10 (mm), -1 = 모름
uint32_t ringHour[RING_H];
int16_t* ringRn = nullptr;           // [MAX_STN * RING_H]

// ---------- 이번 관측 값 ----------
struct Obs { int16_t wd; float ws, ta; int8_t re; float rn15, rn60; float hm; bool has; };
Obs* obs = nullptr;                  // [MAX_STN]

WebServer server(80);
DNSServer dns;
bool portalMode = false;
int64_t lastDoneSlot = -1;

// =====================================================================
// LED
// =====================================================================
void led(uint8_t r, uint8_t g, uint8_t b) {
#if ESP_ARDUINO_VERSION_MAJOR >= 3
  rgbLedWrite(LED_PIN, r, g, b);
#else
  neopixelWrite(LED_PIN, r, g, b);
#endif
}
void ledOk()   { led(0, 12, 0); }
void ledBusy() { led(12, 8, 0); }
void ledErr()  { led(16, 0, 0); }
void ledCfg()  { led(0, 0, 16); }

void feed() { esp_task_wdt_reset(); }

void logf(const char* fmt, ...) {
  char buf[256]; va_list ap; va_start(ap, fmt); vsnprintf(buf, sizeof(buf), fmt, ap); va_end(ap);
  Serial.println(buf);
}

void setErr(const String& e) { st.lastErr = e; logf("[오류] %s", e.c_str()); }

// =====================================================================
// 설정 저장/읽기
// =====================================================================
void loadCfg() {
  prefs.begin("bfw", true);
  cfgSsid    = prefs.getString("ssid", "");
  cfgPass    = prefs.getString("pass", "");
  cfgKma     = prefs.getString("kma", "");
  cfgToken   = prefs.getString("token", "");
  cfgRepo    = prefs.getString("repo", "hoochi1024/riders-weather");
  cfgBranch  = prefs.getString("branch", "gh-pages");
  cfgAdminPw = prefs.getString("adminpw", "bfriders1");
  cfgIp      = prefs.getString("ip", "");
  prefs.end();
}

bool cfgReady() { return cfgSsid.length() && cfgKma.length() && cfgToken.length() && cfgRepo.length(); }

// =====================================================================
// 설정 화면 (기기가 BF-WEATHER 와이파이를 띄우고, 폰으로 붙어서 넣음)
// =====================================================================
String htmlEsc(const String& s) {
  String o; for (char c : s) { if (c == '<') o += "&lt;"; else if (c == '>') o += "&gt;"; else if (c == '"') o += "&quot;"; else if (c == '&') o += "&amp;"; else o += c; } return o;
}

void handlePortalRoot() {
  String h = F("<!doctype html><html><head><meta charset=utf-8><meta name=viewport content='width=device-width,initial-scale=1'>"
               "<title>BF WEATHER 설정</title><style>body{font-family:sans-serif;background:#111;color:#eee;padding:16px}"
               "input{width:100%;padding:10px;margin:4px 0 14px;font-size:16px;box-sizing:border-box}"
               "button{width:100%;padding:14px;font-size:18px;background:#3DDC97;border:0}small{color:#aaa}</style></head><body>"
               "<h2>BF WEATHER 설정</h2><form method=post action=/save>");
  h += "집 와이파이 이름<input name=ssid value=\"" + htmlEsc(cfgSsid) + "\">";
  h += F("와이파이 비밀번호 <small>(비우면 그대로)</small><input name=pass type=password>");
  h += String("기상청 API허브 인증키 <small>") + (cfgKma.length() ? "(저장됨, 비우면 그대로)" : "") + "</small><input name=kma>";
  h += String("GitHub 토큰 <small>") + (cfgToken.length() ? "(저장됨, 비우면 그대로)" : "") + "</small><input name=token>";
  h += "저장소 <small>(보통 그대로)</small><input name=repo value=\"" + htmlEsc(cfgRepo) + "\">";
  h += "브랜치 <small>(보통 그대로)</small><input name=branch value=\"" + htmlEsc(cfgBranch) + "\">";
  h += F("관리 비밀번호 <small>(설정 와이파이·무선 업데이트용, 8자 이상, 비우면 그대로)</small><input name=adminpw type=password>");
  h += F("<button type=submit>저장하고 다시 시작</button></form></body></html>");
  server.send(200, "text/html; charset=utf-8", h);
}

void handlePortalSave() {
  prefs.begin("bfw", false);
  auto keep = [&](const char* arg, const char* key, bool allowEmpty) {
    String v = server.arg(arg); v.trim();
    if (v.length() || allowEmpty) prefs.putString(key, v);
  };
  keep("ssid", "ssid", true);
  keep("pass", "pass", false);
  keep("kma", "kma", false);
  keep("token", "token", false);
  keep("repo", "repo", true);
  keep("branch", "branch", true);
  String apw = server.arg("adminpw"); apw.trim();
  if (apw.length() >= 8) prefs.putString("adminpw", apw);
  prefs.end();
  server.send(200, "text/html; charset=utf-8",
              "<meta charset=utf-8><body style='font-family:sans-serif;background:#111;color:#eee;padding:16px'>"
              "<h2>저장했습니다. 기기가 다시 시작합니다.</h2><p>LED가 초록이 되면 정상입니다.</p></body>");
  delay(1500);
  ESP.restart();
}

void startPortal() {
  portalMode = true;
  ledCfg();
  WiFi.disconnect(true);
  WiFi.mode(WIFI_AP_STA);   // STA도 켜 둬야 시리얼 scan이 됨
  WiFi.softAP(AP_NAME, cfgAdminPw.c_str());
  dns.start(53, "*", WiFi.softAPIP());
  server.on("/", HTTP_GET, handlePortalRoot);
  server.on("/save", HTTP_POST, handlePortalSave);
  server.onNotFound(handlePortalRoot);   // 어떤 주소로 가도 설정 화면
  server.begin();
  logf("설정 화면: 와이파이 %s (비밀번호 %s) → http://192.168.4.1", AP_NAME, cfgAdminPw.c_str());
}

// =====================================================================
// 상태 화면 (평소 운영 중, 같은 와이파이에서 http://bf-weather.local)
// 비밀 값은 보여 주지 않는다
// =====================================================================
String fmtTime(time_t t) {
  if (!t) return "-";
  struct tm tmv; localtime_r(&t, &tmv); char b[32]; strftime(b, sizeof(b), "%m-%d %H:%M:%S", &tmv); return b;
}

void handleStatus() {
  int filled = 0; uint32_t nowH = time(nullptr) / 3600;
  for (int i = 0; i < RING_H; i++) if (ringHour[i] && nowH - ringHour[i] < 24) filled++;
  String h = F("<!doctype html><meta charset=utf-8><meta name=viewport content='width=device-width,initial-scale=1'>"
               "<meta http-equiv=refresh content=30><body style='font-family:sans-serif;background:#111;color:#eee;padding:16px'>"
               "<h2>BF WEATHER</h2><table cellpadding=4>");
  h += "<tr><td>펌웨어</td><td>" FW_VERSION "</td></tr>";
  h += "<tr><td>켜진 시각</td><td>" + fmtTime(st.bootAt) + "</td></tr>";
  h += "<tr><td>마지막 성공</td><td>" + fmtTime(st.lastOk) + "</td></tr>";
  h += "<tr><td>마지막 관측 시각</td><td>" + (st.lastObs.length() ? st.lastObs : String("-")) + "</td></tr>";
  h += "<tr><td>지점 수</td><td>" + String(st.lastStations) + "</td></tr>";
  h += "<tr><td>지점 위치표</td><td>" + fmtTime(st.lastStnOk) + "</td></tr>";
  h += "<tr><td>24시간 비 칸</td><td>" + String(filled) + " / 24</td></tr>";
  h += "<tr><td>성공 / 실패</td><td>" + String(st.okCount) + " / " + String(st.failCount) + "</td></tr>";
  h += "<tr><td>마지막 오류</td><td>" + htmlEsc(st.lastErr.length() ? st.lastErr : String("-")) + "</td></tr>";
  h += "<tr><td>와이파이 세기</td><td>" + String(WiFi.RSSI()) + " dBm</td></tr>";
  h += "<tr><td>남은 메모리</td><td>" + String(ESP.getFreeHeap() / 1024) + " KB / PSRAM " + String(ESP.getFreePsram() / 1024) + " KB</td></tr>";
  h += F("</table><p><small>설정을 바꾸려면 BOOT 버튼을 5초 누르세요.</small></p></body>");
  server.send(200, "text/html; charset=utf-8", h);
}

// =====================================================================
// HTTPS 요청
// =====================================================================
// 응답 본문은 PSRAM에 담긴다 (PSRAM 켜져 있으면 큰 String은 자동으로 PSRAM)
int httpsRequest(const String& url, const char* method, const String& body, String& out, bool github) {
  uint16_t readMs = github ? 25000 : 60000;   // 기상청 지점정보는 느리게 올 때가 있음
  WiFiClientSecure client;
  client.setCACert(ROOT_CAS);
  HTTPClient http;
  http.setConnectTimeout(15000);
  http.setTimeout(readMs);
  http.setReuse(false);
  if (!http.begin(client, url)) { out = "begin 실패"; return -1; }
  http.addHeader("User-Agent", "bf-weather/" FW_VERSION);
  if (github) {
    http.addHeader("Authorization", "Bearer " + cfgToken);
    http.addHeader("Accept", "application/vnd.github+json");
    http.addHeader("X-GitHub-Api-Version", "2022-11-28");
    http.addHeader("Content-Type", "application/json");
  }
  feed();
  int code;
  if (!strcmp(method, "GET")) code = http.GET();
  else code = http.sendRequest(method, (uint8_t*)body.c_str(), body.length());
  feed();
  if (code > 0) out = http.getString(); else out = http.errorToString(code);
  http.end();
  feed();
  return code;
}

// =====================================================================
// 기상청 응답 읽기 공통: '#' 머리말에서 칸 이름 찾아 위치 기억
// =====================================================================
// 한 줄을 공백/쉼표로 나눔 ('=' 같은 끝 표시는 버림)
int splitTokens(const char* line, int len, const char** tok, int* tlen, int maxTok) {
  int n = 0, i = 0;
  while (i < len && n < maxTok) {
    while (i < len && (line[i] == ' ' || line[i] == ',' || line[i] == '\t' || line[i] == '\r')) i++;
    if (i >= len) break;
    int s = i;
    while (i < len && line[i] != ' ' && line[i] != ',' && line[i] != '\t' && line[i] != '\r') i++;
    if (i - s == 1 && line[s] == '=') continue;
    tok[n] = line + s; tlen[n] = i - s; n++;
  }
  return n;
}

int colIndex(const char** tok, const int* tlen, int n, const char* name) {
  int nl = strlen(name);
  for (int i = 0; i < n; i++) if (tlen[i] == nl && !strncmp(tok[i], name, nl)) return i;
  return -1;
}

double tokNum(const char* t, int l) { char b[24]; int k = l < 23 ? l : 23; memcpy(b, t, k); b[k] = 0; return atof(b); }

// =====================================================================
// 지점 위치표 (AWS, 없으면 지상(SFC)으로 채움) — 하루 한 번
// =====================================================================
int parseStnInfo(const String& body) {
  const char* p = body.c_str(); int len = body.length();
  int cStn = 0, cLon = 1, cLat = 2, got = 0;
  const char* tok[40]; int tl[40];
  int i = 0;
  while (i < len) {
    int s = i; while (i < len && p[i] != '\n') i++;
    int l = i - s; i++;
    if (l <= 0) continue;
    if (p[s] == '#') {
      int n = splitTokens(p + s + 1, l - 1, tok, tl, 40);
      int a = colIndex(tok, tl, n, "STN"), b = colIndex(tok, tl, n, "LON"), c = colIndex(tok, tl, n, "LAT");
      if (a < 0) a = colIndex(tok, tl, n, "STN_ID");
      if (a >= 0 && b >= 0 && c >= 0) { cStn = a; cLon = b; cLat = c; }
      continue;
    }
    int n = splitTokens(p + s, l, tok, tl, 40);
    int need = max(cStn, max(cLon, cLat));
    if (n <= need) continue;
    int id = (int)tokNum(tok[cStn], tl[cStn]);
    double lon = tokNum(tok[cLon], tl[cLon]), lat = tokNum(tok[cLat], tl[cLat]);
    if (lat > 120 && lon < 45) { double t = lat; lat = lon; lon = t; }   // 칸 순서가 반대인 경우
    if (id <= 0 || id >= MAX_STN) continue;
    if (lat < 32 || lat > 39.5 || lon < 124 || lon > 132) continue;   // 남한 둘레 밖은 버림
    if (stnPos[id].lat == 0) got++;
    stnPos[id].lat = lat; stnPos[id].lon = lon;
  }
  return got;
}

void saveStnPos() {
  File f = FFat.open("/stn.bin", FILE_WRITE);
  if (f) { f.write((uint8_t*)stnPos, sizeof(StnPos) * MAX_STN); f.close(); }
}
void loadStnPos() {
  File f = FFat.open("/stn.bin", FILE_READ);
  if (f && f.size() == sizeof(StnPos) * MAX_STN) f.read((uint8_t*)stnPos, sizeof(StnPos) * MAX_STN);
  if (f) f.close();
}

bool refreshStations() {
  time_t now = time(nullptr); struct tm tmv; localtime_r(&now, &tmv);
  char tm[16]; strftime(tm, sizeof(tm), "%Y%m%d%H00", &tmv);
  int total = 0;
  for (const char* inf : {"AWS", "SFC"}) {
    String body;
    String url = String(KMA_HOST) + "/api/typ01/url/stn_inf.php?inf=" + inf + "&stn=&tm=" + tm + "&help=0&authKey=" + cfgKma;
    int code = httpsRequest(url, "GET", "", body, false);
    if (code != 200) { setErr(String("지점정보 ") + inf + " HTTP " + code + " " + body.substring(0, 80)); continue; }
    int got = parseStnInfo(body);
    logf("지점정보 %s: 새로 %d곳", inf, got);
    total += got;
  }
  int have = 0; for (int i = 0; i < MAX_STN; i++) if (stnPos[i].lat != 0) have++;
  if (have > 100) { saveStnPos(); st.lastStnOk = now; return true; }
  setErr("지점 위치표를 못 받았습니다 (" + String(have) + "곳)");
  return false;
}

// =====================================================================
// 24시간 비 칸 저장/읽기
// =====================================================================
void saveRing() {
  File f = FFat.open("/ring.bin", FILE_WRITE);
  if (!f) return;
  f.write((uint8_t*)ringHour, sizeof(ringHour));
  f.write((uint8_t*)ringRn, sizeof(int16_t) * MAX_STN * RING_H);
  f.close();
}
void loadRing() {
  File f = FFat.open("/ring.bin", FILE_READ);
  if (f && f.size() == sizeof(ringHour) + sizeof(int16_t) * MAX_STN * RING_H) {
    f.read((uint8_t*)ringHour, sizeof(ringHour));
    f.read((uint8_t*)ringRn, sizeof(int16_t) * MAX_STN * RING_H);
  }
  if (f) f.close();
}

// 관측 시각의 '시'가 처음 들어오면 그 시간 칸에 60분 비 양 기록
void recordHour(uint32_t obsHour) {
  int slot = obsHour % RING_H;
  if (ringHour[slot] == obsHour) return;
  ringHour[slot] = obsHour;
  for (int id = 0; id < MAX_STN; id++) {
    int16_t v = -1;
    if (obs[id].has && obs[id].rn60 >= 0) v = (int16_t)lroundf(obs[id].rn60 * 10);
    ringRn[id * RING_H + slot] = v;
  }
  saveRing();
}

// 지난 24시간 비 양. 12시간 넘게 모였을 때만 (앱과 같은 기준), 아니면 -1
float rain24(int id, uint32_t nowHour) {
  int got = 0; int sum = 0;
  for (int i = 0; i < RING_H; i++) {
    if (!ringHour[i] || nowHour - ringHour[i] >= 24) continue;
    int16_t v = ringRn[id * RING_H + i];
    if (v < 0) continue;
    got++; sum += v;
  }
  return got >= 12 ? sum / 10.0f : -1;
}

// =====================================================================
// AWS 매분자료 받기 (전국 한 번에)
// =====================================================================
// 성공하면 관측 시각(yyyymmddhhmi)을 돌려줌, 실패하면 빈 문자열
String fetchAws(time_t target) {
  struct tm tmv; localtime_r(&target, &tmv);
  char tm2[16]; strftime(tm2, sizeof(tm2), "%Y%m%d%H%M", &tmv);
  String body;
  String url = String(KMA_HOST) + "/api/typ01/cgi-bin/url/nph-aws2_min?tm2=" + tm2 + "&stn=0&disp=0&help=0&authKey=" + cfgKma;
  int code = httpsRequest(url, "GET", "", body, false);
  if (code != 200) { setErr("AWS HTTP " + String(code) + " " + body.substring(0, 80)); return ""; }

  for (int i = 0; i < MAX_STN; i++) obs[i].has = false;
  const char* p = body.c_str(); int len = body.length();
  // 기본 칸 위치 (명세서 순서), 머리말이 있으면 그걸로 맞춤
  int cTm = 0, cStn = 1, cWd = 6, cWs = 7, cTa = 8, cRe = 9, cRn15 = 10, cRn60 = 11, cHm = 14;
  const char* tok[40]; int tl[40];
  int count = 0; String obsTm; int dataLines = 0; String firstData;
  int i = 0;
  while (i < len) {
    int s = i; while (i < len && p[i] != '\n') i++;
    int l = i - s; i++;
    if (l <= 0) continue;
    if (p[s] == '#') {
      int n = splitTokens(p + s + 1, l - 1, tok, tl, 40);
      int a = colIndex(tok, tl, n, "STN");
      int w = colIndex(tok, tl, n, "WD10");
      if (a >= 0 && w >= 0) {
        // 이름을 못 찾은 칸은 명세서 순서로 둠
        auto pick = [&](const char* nm, int def) { int k = colIndex(tok, tl, n, nm); return k >= 0 ? k : def; };
        cTm = 0; cStn = a; cWd = w; cWs = pick("WS10", w + 1);
        cTa = pick("TA", 8); cRe = pick("RE", 9); cHm = pick("HM", 14);
        cRn15 = pick("RN-15m", -1); if (cRn15 < 0) cRn15 = pick("RN_15m", 10);
        cRn60 = pick("RN-60m", -1); if (cRn60 < 0) cRn60 = pick("RN_60m", -1); if (cRn60 < 0) cRn60 = pick("RN-60M", 11);
        logf("AWS 머리말 칸: STN=%d WD10=%d WS10=%d TA=%d RE=%d RN60=%d HM=%d", cStn, cWd, cWs, cTa, cRe, cRn60, cHm);
      }
      continue;
    }
    int n = splitTokens(p + s, l, tok, tl, 40);
    dataLines++;
    if (!firstData.length()) firstData = String(p + s, (unsigned int)min(l, 160));
    int need = max(max(max(cWs, cTa), max(cRe, cRn60)), max(cHm, cWd));
    if (n <= need) continue;
    if (tl[cTm] != 12) continue;
    int id = (int)tokNum(tok[cStn], tl[cStn]);
    if (id <= 0 || id >= MAX_STN) continue;
    Obs& o = obs[id];
    double wd = tokNum(tok[cWd], tl[cWd]), ws = tokNum(tok[cWs], tl[cWs]);
    double ta = tokNum(tok[cTa], tl[cTa]), re = tokNum(tok[cRe], tl[cRe]);
    double rn = tokNum(tok[cRn60], tl[cRn60]), hm = tokNum(tok[cHm], tl[cHm]);
    double rn15 = n > cRn15 ? tokNum(tok[cRn15], tl[cRn15]) : -99;
    // -50 이하 = 관측 없음/오류 (명세서)
    o.wd   = (wd > -50 && ws > -50) ? (int16_t)lround(wd) : -1;
    o.ws   = (ws > -50) ? ws : -1;
    o.ta   = (ta > -50) ? ta : -99;
    o.re   = (re > -50 && re >= 0) ? (re > 0 ? 1 : 0) : -1;
    o.rn60 = (rn > -50 && rn >= 0) ? rn : -1;
    o.rn15 = (rn15 > -50 && rn15 >= 0) ? rn15 : -1;
    o.hm   = (hm > -50 && hm >= 0) ? hm : -1;
    o.has  = true;
    if (!obsTm.length()) { char b[13]; memcpy(b, tok[cTm], 12); b[12] = 0; obsTm = b; }
    count++;
  }
  if (count < 100) {
    setErr("AWS 지점이 너무 적습니다 (" + String(count) + "곳, 자료 줄 " + String(dataLines) + "개)");
    logf("---- 기상청 응답 앞부분 (%u바이트) ----", body.length());
    Serial.println(body.substring(0, 1200));
    if (firstData.length()) logf("첫 자료 줄: %s", firstData.c_str());
    logf("---- 끝 ----");
    return "";
  }
  st.lastStations = count;
  return obsTm;
}

// =====================================================================
// aws.json 만들기
// =====================================================================
// 값 하나 쓰기 (없으면 null)
void putNum(String& s, double v, bool valid, int dec) {
  if (!valid) { s += "null"; return; }
  char b[20]; dtostrf(v, 0, dec, b); s += b;
}

bool buildJson(const String& obsTm, String& out) {
  time_t now = time(nullptr);
  struct tm tmv = {};
  // 관측 시각 → epoch (KST)
  tmv.tm_year = obsTm.substring(0, 4).toInt() - 1900; tmv.tm_mon = obsTm.substring(4, 6).toInt() - 1;
  tmv.tm_mday = obsTm.substring(6, 8).toInt(); tmv.tm_hour = obsTm.substring(8, 10).toInt();
  tmv.tm_min = obsTm.substring(10, 12).toInt(); tmv.tm_isdst = 0;
  time_t obsEpoch = mktime(&tmv);
  uint32_t nowHour = obsEpoch / 3600;

  out = "";
  out.reserve(40000);
  out += "{\"v\":1,\"made\":"; out += String((uint32_t)now);
  out += ",\"obs\":"; out += String((uint32_t)obsEpoch);
  out += ",\"src\":\"기상청 API허브 AWS 매분자료\"";
  out += ",\"cols\":[\"stn\",\"lat\",\"lon\",\"wd\",\"ws\",\"ta\",\"re\",\"rn15\",\"rn60\",\"rn24\",\"hm\"]";
  out += ",\"unit\":\"wd=deg(불어오는 방향, 10분 평균) ws=m/s(10분 평균) ta=C re=0/1 rn=mm hm=%\"";
  out += ",\"st\":[";
  int n = 0;
  for (int id = 1; id < MAX_STN; id++) {
    if (!obs[id].has || stnPos[id].lat == 0) continue;
    Obs& o = obs[id];
    if (n++) out += ',';
    out += '['; out += String(id); out += ',';
    putNum(out, stnPos[id].lat, true, 4); out += ',';
    putNum(out, stnPos[id].lon, true, 4); out += ',';
    putNum(out, o.wd, o.wd >= 0, 0); out += ',';
    putNum(out, o.ws, o.ws >= 0, 1); out += ',';
    putNum(out, o.ta, o.ta > -50, 1); out += ',';
    putNum(out, o.re, o.re >= 0, 0); out += ',';
    putNum(out, o.rn15, o.rn15 >= 0, 1); out += ',';
    putNum(out, o.rn60, o.rn60 >= 0, 1); out += ',';
    float r24 = rain24(id, nowHour);
    putNum(out, r24, r24 >= 0, 1); out += ',';
    putNum(out, o.hm, o.hm >= 0, 0);
    out += ']';
    if ((n & 63) == 0) feed();
  }
  out += "]}";
  return n >= 100;
}

// =====================================================================
// GitHub에 올리기: 옛 기록 없이 새 커밋 하나로 브랜치를 덮어씀
//   blob → tree → commit(부모 없음) → ref 강제 이동
// =====================================================================
String jsonSha(const String& resp) {
  int k = resp.indexOf("\"sha\":\"");
  if (k < 0) return "";
  return resp.substring(k + 7, k + 47);
}

bool uploadGithub(const String& json, const String& obsTm) {
  String api = "https://api.github.com/repos/" + cfgRepo;
  String resp;

  // 1) blob (base64)
  size_t b64len = 0;
  mbedtls_base64_encode(nullptr, 0, &b64len, (const unsigned char*)json.c_str(), json.length());
  char* b64 = (char*)ps_malloc(b64len + 1);
  if (!b64) { setErr("메모리 부족 (base64)"); return false; }
  mbedtls_base64_encode((unsigned char*)b64, b64len + 1, &b64len, (const unsigned char*)json.c_str(), json.length());
  b64[b64len] = 0;
  String body; body.reserve(b64len + 64);
  body += "{\"encoding\":\"base64\",\"content\":\""; body += b64; body += "\"}";
  free(b64);
  int code = httpsRequest(api + "/git/blobs", "POST", body, resp, true);
  body = "";
  if (code != 201) { setErr("GitHub blob HTTP " + String(code) + " " + resp.substring(0, 100)); return false; }
  String blobSha = jsonSha(resp);

  // 2) tree (aws.json + 안내 페이지 + .nojekyll)
  body = "{\"tree\":["
         "{\"path\":\"aws.json\",\"mode\":\"100644\",\"type\":\"blob\",\"sha\":\"" + blobSha + "\"},"
         "{\"path\":\".nojekyll\",\"mode\":\"100644\",\"type\":\"blob\",\"content\":\"\"},"
         "{\"path\":\"index.html\",\"mode\":\"100644\",\"type\":\"blob\",\"content\":"
         "\"<!doctype html><meta charset=utf-8><title>riders-weather</title><p>BF RIDERS 날씨 파일 자리입니다. 자료 출처: 기상청</p>\\n\"}"
         "]}";
  code = httpsRequest(api + "/git/trees", "POST", body, resp, true);
  if (code != 201) { setErr("GitHub tree HTTP " + String(code) + " " + resp.substring(0, 100)); return false; }
  String treeSha = jsonSha(resp);

  // 3) commit (부모 없음 → 기록이 쌓이지 않음)
  body = "{\"message\":\"날씨 " + obsTm + "\",\"tree\":\"" + treeSha + "\",\"parents\":[]}";
  code = httpsRequest(api + "/git/commits", "POST", body, resp, true);
  if (code != 201) { setErr("GitHub commit HTTP " + String(code) + " " + resp.substring(0, 100)); return false; }
  String commitSha = jsonSha(resp);

  // 4) 브랜치를 새 커밋으로
  body = "{\"sha\":\"" + commitSha + "\",\"force\":true}";
  code = httpsRequest(api + "/git/refs/heads/" + cfgBranch, "PATCH", body, resp, true);
  if (code != 200) { setErr("GitHub ref HTTP " + String(code) + " " + resp.substring(0, 100)); return false; }
  return true;
}

// =====================================================================
// 한 번 돌기: 받기 → 24시간 칸 → 파일 → 올리기
// =====================================================================
bool runCycle() {
  ledBusy();
  st.lastTry = time(nullptr);
  bool needStn = !st.lastStnOk || time(nullptr) - st.lastStnOk > 24 * 3600;
  if (needStn) refreshStations();

  // 1~2분 전 관측을 요청 (막 끝난 분은 아직 안 모였을 수 있음)
  String obsTm = fetchAws(time(nullptr) - 120);
  if (!obsTm.length()) obsTm = fetchAws(time(nullptr) - 300);
  if (!obsTm.length()) { ledErr(); st.failCount++; return false; }

  struct tm tmv = {};
  tmv.tm_year = obsTm.substring(0, 4).toInt() - 1900; tmv.tm_mon = obsTm.substring(4, 6).toInt() - 1;
  tmv.tm_mday = obsTm.substring(6, 8).toInt(); tmv.tm_hour = obsTm.substring(8, 10).toInt();
  tmv.tm_min = obsTm.substring(10, 12).toInt();
  recordHour(mktime(&tmv) / 3600);

  String json;
  if (!buildJson(obsTm, json)) { setErr("파일 만들기 실패 (지점 위치표 확인)"); ledErr(); st.failCount++; return false; }
  logf("aws.json %d바이트, 지점 %d곳, 관측 %s", json.length(), st.lastStations, obsTm.c_str());
  if (!uploadGithub(json, obsTm)) { ledErr(); st.failCount++; return false; }

  st.lastOk = time(nullptr); st.lastObs = obsTm; st.okCount++; st.lastErr = "";
  ledOk();
  return true;
}

// =====================================================================
// 시리얼로 설정 넣기 (Arduino IDE 시리얼 모니터, 115200, 줄 끝 "Newline")
//   ssid 와이파이이름 / pass 비밀번호 / kma 인증키 / token 토큰
//   repo / branch / adminpw / show / scan / restart / help
// =====================================================================
String serialLine;

void printHelp() {
  Serial.println(F("---- 시리얼 명령 (한 줄씩, 보내면 바로 저장) ----"));
  Serial.println(F("ssid 와이파이이름     예) ssid MyHome_2G"));
  Serial.println(F("pass 와이파이비밀번호"));
  Serial.println(F("kma API허브인증키"));
  Serial.println(F("token github_pat_..."));
  Serial.println(F("repo hoochi1024/riders-weather   branch gh-pages   adminpw 관리비밀번호(8자 이상)"));
  Serial.println(F("ip 192.168.0.50 192.168.0.1   고정 주소 쓰기 (IP 게이트웨이 [DNS]) / ip dhcp = 자동으로 되돌리기"));
  Serial.println(F("show     저장된 값 보기 (비밀 값은 앞뒤만)"));
  Serial.println(F("scan     주변 와이파이 찾기"));
  Serial.println(F("restart  저장한 값으로 다시 시작"));
}

String mask(const String& v) {
  if (!v.length()) return "(비어 있음)";
  if (v.length() <= 8) return v.substring(0, 2) + "…(" + v.length() + "자)";
  return v.substring(0, 4) + "…" + v.substring(v.length() - 3) + " (" + v.length() + "자)";
}

void handleSerialCmd(String line) {
  line.trim();
  if (!line.length()) return;
  int sp = line.indexOf(' ');
  String cmd = sp < 0 ? line : line.substring(0, sp);
  String val = sp < 0 ? "" : line.substring(sp + 1);
  val.trim();
  cmd.toLowerCase();
  const char* key = nullptr;
  if (cmd == "ssid") key = "ssid";
  else if (cmd == "pass") key = "pass";
  else if (cmd == "kma") key = "kma";
  else if (cmd == "token") key = "token";
  else if (cmd == "repo") key = "repo";
  else if (cmd == "branch") key = "branch";
  else if (cmd == "adminpw") {
    if (val.length() < 8) { Serial.println(F("관리 비밀번호는 8자 이상이어야 합니다.")); return; }
    key = "adminpw";
  }
  if (key) {
    if (!val.length() && strcmp(key, "pass")) { Serial.printf("%s 값이 비었습니다.\n", key); return; }
    prefs.begin("bfw", false); prefs.putString(key, val); prefs.end();
    loadCfg();
    bool secret = !strcmp(key, "pass") || !strcmp(key, "kma") || !strcmp(key, "token") || !strcmp(key, "adminpw");
    Serial.printf("저장했습니다: %s = %s\n", key, secret ? mask(val).c_str() : val.c_str());
    Serial.println(F("다 넣었으면 restart 를 보내세요."));
    return;
  }
  if (cmd == "ip") {
    if (val == "dhcp" || !val.length()) { prefs.begin("bfw", false); prefs.remove("ip"); prefs.end(); loadCfg(); Serial.println(F("자동 주소(DHCP)로 되돌렸습니다. restart 를 보내세요.")); return; }
    IPAddress a, g, d; int s1 = val.indexOf(' ');
    String sa = s1 < 0 ? val : val.substring(0, s1), rest = s1 < 0 ? "" : val.substring(s1 + 1); rest.trim();
    int s2 = rest.indexOf(' ');
    String sg = s2 < 0 ? rest : rest.substring(0, s2), sd = s2 < 0 ? "" : rest.substring(s2 + 1); sd.trim();
    if (!a.fromString(sa) || !g.fromString(sg) || (sd.length() && !d.fromString(sd))) { Serial.println(F("예) ip 192.168.0.50 192.168.0.1  (IP 게이트웨이)")); return; }
    prefs.begin("bfw", false); prefs.putString("ip", val); prefs.end(); loadCfg();
    Serial.printf("고정 주소 저장: %s\n다 넣었으면 restart 를 보내세요.\n", val.c_str());
    return;
  }
  if (cmd == "show") {
    Serial.printf("ssid    = %s\n", cfgSsid.length() ? cfgSsid.c_str() : "(비어 있음)");
    Serial.printf("pass    = %s\n", mask(cfgPass).c_str());
    Serial.printf("kma     = %s\n", mask(cfgKma).c_str());
    Serial.printf("token   = %s\n", mask(cfgToken).c_str());
    Serial.printf("repo    = %s\nbranch  = %s\nadminpw = %s\n", cfgRepo.c_str(), cfgBranch.c_str(), mask(cfgAdminPw).c_str());
    Serial.printf("ip      = %s\n", cfgIp.length() ? cfgIp.c_str() : "자동(DHCP)");
    Serial.printf("와이파이 = %s\n", WiFi.status() == WL_CONNECTED ? WiFi.localIP().toString().c_str() : "연결 안 됨");
    return;
  }
  if (cmd == "scan") {
    Serial.println(F("와이파이 찾는 중…"));
    int n = WiFi.scanNetworks();
    for (int i = 0; i < n; i++) Serial.printf("  %-32s  %4d dBm  ch%d\n", WiFi.SSID(i).c_str(), WiFi.RSSI(i), WiFi.channel(i));
    Serial.printf("%d개 (ESP32는 2.4 GHz만 보입니다)\n", n);
    WiFi.scanDelete();
    return;
  }
  if (cmd == "restart") { Serial.println(F("다시 시작합니다.")); delay(300); ESP.restart(); }
  if (cmd == "help" || cmd == "?") { printHelp(); return; }
  Serial.println(F("모르는 명령입니다. help 를 보내 보세요."));
}

void pollSerial() {
  while (Serial.available()) {
    char c = Serial.read();
    if (c == '\n' || c == '\r') { if (serialLine.length()) { handleSerialCmd(serialLine); serialLine = ""; } }
    else if (serialLine.length() < 300) serialLine += c;
  }
}

// 와이파이가 끊긴 이유를 로그로 (비밀번호 틀림, 이름 못 찾음 등)
void onWifiEvent(WiFiEvent_t event, WiFiEventInfo_t info) {
  if (event == ARDUINO_EVENT_WIFI_STA_CONNECTED) { logf("[와이파이] 공유기에 붙음 (채널 %u), 주소(IP) 받는 중…", info.wifi_sta_connected.channel); return; }
  if (event == ARDUINO_EVENT_WIFI_STA_GOT_IP) { logf("[와이파이] 주소 받음: %s", IPAddress(info.got_ip.ip_info.ip.addr).toString().c_str()); return; }
  if (event == ARDUINO_EVENT_WIFI_STA_LOST_IP) { logf("[와이파이] 주소 잃음"); return; }
  if (event != ARDUINO_EVENT_WIFI_STA_DISCONNECTED) return;
  uint8_t r = info.wifi_sta_disconnected.reason;
  const char* why = "기타";
  if (r == WIFI_REASON_NO_AP_FOUND) why = "와이파이 이름을 못 찾음 (이름 오타 또는 5 GHz)";
  else if (r == WIFI_REASON_AUTH_FAIL || r == WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT || r == WIFI_REASON_HANDSHAKE_TIMEOUT
           || r == WIFI_REASON_802_1X_AUTH_FAILED) why = "비밀번호가 틀린 것 같음";
  else if (r == WIFI_REASON_ASSOC_FAIL || r == WIFI_REASON_AUTH_EXPIRE) why = "공유기가 연결을 받아 주지 않음";
  else if (r == WIFI_REASON_BEACON_TIMEOUT) why = "신호 약함";
  static uint32_t lastLog = 0; static uint8_t lastR = 0;
  if (r == WIFI_REASON_ASSOC_LEAVE) return;   // 8 = 기기가 다시 붙으려고 스스로 끊은 것 (원인 아님)
  if (r != lastR || millis() - lastLog > 5000) { lastLog = millis(); lastR = r; logf("[와이파이] 끊김 이유 %u: %s", r, why); st.lastErr = String("와이파이: ") + why; }
}

// =====================================================================
// 시작
// =====================================================================
bool connectWifi(uint32_t waitMs) {
  WiFi.mode(WIFI_STA);
  WiFi.onEvent(onWifiEvent);
  WiFi.setHostname(HOST_NAME);
  // 같은 이름 와이파이가 여러 개(공유기+중계기)면 가장 센 쪽에 붙기. 기본값은 먼저 찾은 쪽에 붙어서 약한 쪽에 걸릴 수 있음
  WiFi.setScanMethod(WIFI_ALL_CHANNEL_SCAN);
  WiFi.setSortMethod(WIFI_CONNECT_AP_BY_SIGNAL);
  // 고정 주소 (공유기가 주소를 안 줄 때). "IP 게이트웨이 [DNS]", 서브넷은 255.255.255.0
  if (cfgIp.length()) {
    IPAddress a, g, d; int s1 = cfgIp.indexOf(' '); String rest = cfgIp.substring(s1 + 1); int s2 = rest.indexOf(' ');
    if (s1 > 0 && a.fromString(cfgIp.substring(0, s1)) && g.fromString(s2 < 0 ? rest : rest.substring(0, s2))) {
      if (s2 < 0 || !d.fromString(rest.substring(s2 + 1))) d = g;
      WiFi.config(a, g, IPAddress(255, 255, 255, 0), d, IPAddress(8, 8, 8, 8));
      logf("[와이파이] 고정 주소 %s 사용", a.toString().c_str());
    }
  }
  WiFi.setAutoReconnect(true);
  WiFi.begin(cfgSsid.c_str(), cfgPass.c_str());
  uint32_t t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < waitMs) { delay(250); feed(); pollSerial(); }
  return WiFi.status() == WL_CONNECTED;
}

bool bootHeld(uint32_t ms) {
  if (digitalRead(BOOT_PIN) != LOW) return false;
  uint32_t t0 = millis();
  while (digitalRead(BOOT_PIN) == LOW) { if (millis() - t0 >= ms) return true; delay(20); feed(); }
  return false;
}

void setup() {
  Serial.begin(115200);
  delay(300);
  pinMode(BOOT_PIN, INPUT_PULLUP);
  ledBusy();

  // 멈춤 감시 (180초 안에 응답 없으면 재시작)
  esp_task_wdt_config_t wcfg = { .timeout_ms = WDT_SEC * 1000, .idle_core_mask = 0, .trigger_panic = true };
  if (esp_task_wdt_reconfigure(&wcfg) != ESP_OK) esp_task_wdt_init(&wcfg);
  esp_task_wdt_add(nullptr);

  logf("BF WEATHER %s 시작, PSRAM %u KB", FW_VERSION, ESP.getPsramSize() / 1024);
  logf("시리얼로 설정하려면 help 를 보내세요 (줄 끝: Newline)");
  stnPos = (StnPos*)ps_calloc(MAX_STN, sizeof(StnPos));
  ringRn = (int16_t*)ps_malloc(sizeof(int16_t) * MAX_STN * RING_H);
  obs    = (Obs*)ps_calloc(MAX_STN, sizeof(Obs));
  if (!stnPos || !ringRn || !obs) {
    logf("PSRAM 없음: 보드 설정에서 PSRAM을 'OPI PSRAM'으로 켜세요");
    while (true) { ledErr(); delay(300); led(0, 0, 0); delay(300); feed(); }
  }
  memset(ringHour, 0, sizeof(ringHour));
  for (int i = 0; i < MAX_STN * RING_H; i++) ringRn[i] = -1;

  if (!FFat.begin(true)) logf("FFat 시작 실패: 도구 메뉴 Partition Scheme을 '16M Flash (3MB APP/9.9MB FATFS)'로 바꿔 다시 올리세요 (지금은 재시작하면 24시간 비 칸이 사라짐)");
  loadStnPos();
  loadRing();
  loadCfg();

  prefs.begin("bfw", false); bool wantPortal = prefs.getBool("portal", false); if (wantPortal) prefs.remove("portal"); prefs.end();
  if (!cfgReady() || wantPortal || bootHeld(5000)) { startPortal(); return; }

  if (!connectWifi(30000)) { logf("와이파이 연결 실패 (%s), 계속 다시 시도합니다. 시리얼로 ssid/pass 를 다시 넣을 수 있습니다", cfgSsid.c_str()); ledErr(); }
  else logf("와이파이 연결됨: %s", WiFi.localIP().toString().c_str());

  configTzTime("KST-9", "kr.pool.ntp.org", "time.google.com", "pool.ntp.org");
  for (int i = 0; i < 60 && time(nullptr) < 1700000000; i++) { delay(500); feed(); }
  st.bootAt = time(nullptr);

  if (MDNS.begin(HOST_NAME)) MDNS.addService("http", "tcp", 80);
  server.on("/", HTTP_GET, handleStatus);
  server.onNotFound(handleStatus);
  server.begin();

  ArduinoOTA.setHostname(HOST_NAME);
  ArduinoOTA.setPassword(cfgAdminPw.c_str());
  ArduinoOTA.onStart([]() { ledCfg(); esp_task_wdt_delete(nullptr); });
  ArduinoOTA.onError([](ota_error_t e) { esp_task_wdt_add(nullptr); ledErr(); });
  ArduinoOTA.begin();
}

uint32_t lastTryMs = 0;
uint32_t lastWifiTryMs = 0;
uint32_t wifiLostMs = 0;
time_t lastSuccessOrBoot = 0;

void loop() {
  feed();
  pollSerial();
  if (portalMode) {
    dns.processNextRequest(); server.handleClient(); delay(5);
    // 설정이 이미 있는데 15분 동안 아무것도 안 하면 평소 모드로 다시 시작 (실수로 눌렀을 때)
    if (cfgReady() && millis() > 15UL * 60 * 1000) ESP.restart();
    return;
  }

  server.handleClient();
  ArduinoOTA.handle();

  // BOOT 5초 → 설정 화면으로 다시 시작
  if (bootHeld(5000)) { prefs.begin("bfw", false); prefs.putBool("portal", true); prefs.end(); logf("BOOT 5초: 설정 화면으로 다시 시작"); delay(200); ESP.restart(); }

  // 와이파이 끊김 → 30초마다 다시 붙기, 10분 넘게 안 되면 재시작
  if (WiFi.status() != WL_CONNECTED) {
    ledErr();
    if (!wifiLostMs) wifiLostMs = millis();
    if (millis() - wifiLostMs > 600000UL) { logf("와이파이 10분 끊김, 재시작"); delay(200); ESP.restart(); }
    if (millis() - lastWifiTryMs > 30000) { lastWifiTryMs = millis(); logf("[와이파이] 다시 붙는 중: %s", cfgSsid.c_str()); WiFi.disconnect(); delay(100); WiFi.begin(cfgSsid.c_str(), cfgPass.c_str()); }
    delay(50);
    return;
  }
  wifiLostMs = 0;

  time_t now = time(nullptr);
  if (now < 1700000000) { delay(100); return; }       // 시각 아직 못 맞춤
  if (!lastSuccessOrBoot) lastSuccessOrBoot = now;

  // 10분 칸: :02, :12, :22 … 에 한 번. 실패하면 2분 뒤 다시
  int64_t slot = (now - 120) / 600;
  if (slot != lastDoneSlot && millis() - lastTryMs > 120000UL) {
    lastTryMs = millis();
    if (runCycle()) { lastDoneSlot = slot; lastSuccessOrBoot = now; }
  }

  // 45분 동안 한 번도 성공 못 하면 재시작
  if (now - lastSuccessOrBoot > STALE_RESTART_S) { logf("45분 동안 실패, 재시작"); delay(200); ESP.restart(); }

  // 매일 새벽 4시 05분쯤 재시작 (켜진 지 1시간 넘었을 때만)
  struct tm tmv; localtime_r(&now, &tmv);
  if (tmv.tm_hour == 4 && tmv.tm_min == 5 && millis() > 3600000UL) { logf("매일 재시작"); delay(200); ESP.restart(); }

  delay(20);
}
