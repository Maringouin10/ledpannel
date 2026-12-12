// Panneau LED 64x64 (HUB75) — firmware 2.x
// - lit http://<serveur>/api/v2/panel/<id> : réglages, météo, actualités, message, mise à jour OTA
// - si le serveur ne répond pas : va chercher lui-même la météo (Open-Meteo) et les actualités
//   (Radio-Canada), garde le dernier message reçu, et affiche le tableau de bord
// - mise à jour OTA tirée du serveur, avec retour automatique à l'ancien firmware s'il ne démarre pas bien
// - l'ID du panneau et l'adresse du serveur sont dans la NVS (réglables dans le portail Wi-Fi « LedPanel »),
//   donc le même binaire sert à tous les panneaux
#define FW_VERSION "2.0.5"

#include <ESP32-HUB75-MatrixPanel-I2S-DMA.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <WiFiManager.h>
#include <HTTPClient.h>
#include <HTTPUpdate.h>
#include <ArduinoJson.h>
#include <TJpg_Decoder.h>
#include <FS.h>
#include <LittleFS.h>
#include <Preferences.h>
#include <esp_ota_ops.h>
#include "time.h"
#include "texte.h"
#include "icones.h"

// Le serveur lit ce marqueur dans le .bin pour connaître la version (ne pas enlever)
const char LPFW_MARK[] = "LPFW:" FW_VERSION;

#define DEFAULT_ID "2"
#define DEFAULT_SERVER "http://ledpanel.duckdns.org"
#define TZ_QUEBEC "EST5EDT,M3.2.0,M11.1.0"

#define PANEL_RES_X 64
#define PANEL_RES_Y 64
#define PANEL_CHAIN 1

// Bromont et Orford (les mêmes que dans le serveur)
const char *METEO_URL =
    "https://api.open-meteo.com/v1/forecast?latitude=45.3168,45.3156&longitude=-72.6494,-72.2560"
    "&current=temperature_2m,relative_humidity_2m,weather_code,is_day&timezone=America%2FToronto";
const char *NEWS_URL = "https://ici.radio-canada.ca/info/rss/info";
const char *LIEU_NOM[2] = {"BROMONT", "ORFORD"};

MatrixPanel_I2S_DMA *dma = nullptr;
WiFiManager wm;
Preferences prefs;
SemaphoreHandle_t verrou;   // protège tout l'état partagé entre la tâche réseau (cœur 0) et l'affichage

String panelId = DEFAULT_ID;
String serverUrl = DEFAULT_SERVER;

// ------------------------------------------------------------------ état

struct Meteo { bool ok = false; float t = 0; int h = 0; int code = 0; bool jour = true; };
Meteo meteo[2];
String nouvelles[5];
int nbNouvelles = 0;
String message = "";
uint16_t couleurMessage = 0;
uint8_t msgR = 255, msgG = 200, msgB = 0;
String mode = "dashboard";
long revision = -1;   // révision des réglages côté serveur (mise à jour instantanée)
String heureOn = "", heureOff = "";   // heures d'ouverture et de fermeture ("08:15"), vides : toujours allumé
bool serveurOk = false;
bool premierContact = false;
uint8_t luminosite = 150;
bool allume = true;
unsigned long intervalle = 60000;
int scrollSpeed = 35;
volatile int otaPourcent = -1;
volatile bool notifPrete = false;

// --- ancien affichage à 3 lignes (repris de v1led v0.9) ---
const int IMAGE_WIDTH_MAX = 62;
const int IMAGE_HEIGHT = 20;
struct RowData {
  String message, splitText, rawMessage;
  uint16_t color = 0xFFFF;
  int cursorX = 0, yPos = 0, textWidth = 0, fontSize = 2;
  bool isImage = false, isSplit = false;
  uint16_t *imgBuffer = nullptr;
  String imgAFaire;   // image à télécharger, hors du verrou d'affichage
};
struct FrameData {
  bool enabled; uint8_t r, g, b; int mode; uint16_t color565; unsigned long animCounter; int width;
};
RowData rows[3];
FrameData frame = {false, 0, 0, 0, 1, 0, 0, 1};
uint16_t *tempBufferPtr = nullptr;
int tempImgW = 0, tempImgH = 0;

// ------------------------------------------------------------------ utilitaires

struct Verrou {
  Verrou() { xSemaphoreTake(verrou, portMAX_DELAY); }
  ~Verrou() { xSemaphoreGive(verrou); }
};

void getPerimeterCoord(int pos, int &x, int &y) {
  int perimeter = (PANEL_RES_X * 2) + (PANEL_RES_Y * 2) - 4;
  pos = pos % perimeter;
  if (pos < 0) pos += perimeter;
  if (pos < PANEL_RES_X) { x = pos; y = 0; }
  else if (pos < PANEL_RES_X + PANEL_RES_Y - 1) { x = PANEL_RES_X - 1; y = pos - (PANEL_RES_X - 1); }
  else if (pos < PANEL_RES_X * 2 + PANEL_RES_Y - 2) { x = (PANEL_RES_X * 2 + PANEL_RES_Y - 3) - pos; y = PANEL_RES_Y - 1; }
  else { x = 0; y = (PANEL_RES_X * 2 + PANEL_RES_Y * 2 - 4) - pos; }
}

uint16_t colorWheel(byte p) {
  p = 255 - p;
  if (p < 85) return dma->color565(255 - p * 3, 0, p * 3);
  if (p < 170) { p -= 85; return dma->color565(0, p * 3, 255 - p * 3); }
  p -= 170;
  return dma->color565(p * 3, 255 - p * 3, 0);
}

void cleanBitmap(uint16_t *bitmap, uint16_t w, uint16_t h) {
  for (int k = 0; k < w * h; k++) {
    uint16_t c = bitmap[k];
    if (c && ((c & 0xF800) >> 11) <= 4 && ((c & 0x07E0) >> 5) <= 9 && (c & 0x001F) <= 4) bitmap[k] = 0;
  }
}

bool tft_output(int16_t x, int16_t y, uint16_t w, uint16_t h, uint16_t *bitmap) {
  if (!dma || y >= PANEL_RES_Y) return false;
  cleanBitmap(bitmap, w, h);
  dma->drawRGBBitmap(x, y, bitmap, w, h);
  return true;
}

bool memory_output(int16_t x, int16_t y, uint16_t w, uint16_t h, uint16_t *bitmap) {
  if (!tempBufferPtr) return false;
  cleanBitmap(bitmap, w, h);
  for (int j = 0; j < h; j++)
    for (int i = 0; i < w; i++) {
      int ax = x + i, ay = y + j;
      if (ax < tempImgW && ay < tempImgH) tempBufferPtr[ay * tempImgW + ax] = bitmap[j * w + i];
    }
  return true;
}

// Un GET qui choisit HTTP ou HTTPS selon l'adresse
struct Requete {
  HTTPClient http;
  WiFiClient client;
  WiFiClientSecure secure;
  String urlFinale;   // l'adresse qui a répondu, après les redirections
  int get(String url, int timeoutMs) {
    for (int saut = 0; saut < 3; saut++) {
      http.setTimeout(timeoutMs);
      http.setConnectTimeout(min(timeoutMs, 8000));
      http.useHTTP10(true);   // pas de « chunked » : le flux se lit tel quel
      http.setFollowRedirects(HTTPC_DISABLE_FOLLOW_REDIRECTS);
      http.setUserAgent("LedPanel/" FW_VERSION);
      const char *entetes[] = {"Location"};
      bool ok;
      if (url.startsWith("https")) { secure.setInsecure(); ok = http.begin(secure, url); }
      else ok = http.begin(client, url);
      if (!ok) return -1;
      http.collectHeaders(entetes, 1);
      http.addHeader("X-FW-Version", FW_VERSION);
      http.addHeader("X-MAC", WiFi.macAddress());
      http.addHeader("X-RSSI", String(WiFi.RSSI()));          // état du panneau, affiché dans /admin
      http.addHeader("X-Uptime", String(millis() / 1000));
      http.addHeader("X-Heap", String(ESP.getFreeHeap()));
      int code = http.GET();
      urlFinale = url;
      if (code != 301 && code != 302 && code != 307 && code != 308) return code;
      String loc = http.header("Location");
      http.end();
      if (loc.startsWith("/")) {   // adresse relative : même serveur
        int p = url.indexOf('/', url.indexOf("//") + 2);
        loc = (p > 0 ? url.substring(0, p) : url) + loc;
      }
      if (!loc.startsWith("http")) return code;
      url = loc;   // ex. le proxy qui force le HTTPS : on refait la demande en HTTPS
    }
    return -1;
  }
  // Si le serveur a redirigé vers HTTPS, on y passe directement pour les demandes suivantes
  void retenirHttps() {
    if (serverUrl.startsWith("http://") && urlFinale.startsWith("https://")) {
      serverUrl.replace("http://", "https://");
      Serial.println("Serveur en HTTPS : " + serverUrl);
    }
  }
  ~Requete() { http.end(); }
};

// ------------------------------------------------------------------ affichage : réglages

void setupDisplay() {
  if (dma) return;
  HUB75_I2S_CFG mx(PANEL_RES_X, PANEL_RES_Y, PANEL_CHAIN);
  mx.gpio.r1 = 25; mx.gpio.g1 = 26; mx.gpio.b1 = 27;
  mx.gpio.r2 = 14; mx.gpio.g2 = 12; mx.gpio.b2 = 13;
  mx.gpio.a = 23; mx.gpio.b = 19; mx.gpio.c = 5; mx.gpio.d = 17; mx.gpio.e = 18;
  mx.gpio.clk = 16; mx.gpio.lat = 4; mx.gpio.oe = 15;
  mx.double_buff = true;
  dma = new MatrixPanel_I2S_DMA(mx);
  dma->begin();
  dma->setBrightness8(luminosite);
  dma->setTextWrap(false);
  dma->cp437(true);
  rows[0].yPos = 4; rows[1].yPos = 24; rows[2].yPos = 44;
  couleurMessage = dma->color565(msgR, msgG, msgB);
  TJpgDec.setSwapBytes(false);
  TJpgDec.setJpgScale(1);
}

void ecranTexte(const char *l1, const char *l2, const char *l3, uint16_t c3) {
  dma->fillScreen(0);
  dma->setTextSize(1);
  dma->setTextColor(dma->color565(255, 255, 255));
  dma->setCursor(2, 5); dma->print(l1);
  dma->drawFastHLine(0, 15, 64, dma->color565(100, 100, 100));
  dma->setTextColor(dma->color565(200, 200, 200));
  dma->setCursor(2, 22); dma->print(l2);
  dma->setTextColor(c3);
  dma->setCursor(2, 35); dma->print(l3);
  dma->flipDMABuffer();
}

// ------------------------------------------------------------------ ancien affichage (3 lignes)

void calculatePosition(int i) {
  if (rows[i].isImage && !rows[i].isSplit) { rows[i].cursorX = 0; return; }
  String t = rows[i].isSplit ? rows[i].splitText : rows[i].message;
  int avail = rows[i].isSplit ? PANEL_RES_X / 2 : PANEL_RES_X;
  dma->setTextSize(rows[i].fontSize);
  int16_t x1, y1; uint16_t w, h;
  dma->getTextBounds(t.c_str(), 0, 0, &x1, &y1, &w, &h);
  rows[i].textWidth = w;
  if (w <= avail) {
    int c = (avail - (int)w) / 2 - x1 + 1;
    rows[i].cursorX = rows[i].isSplit ? PANEL_RES_X / 2 + c : c;
  } else rows[i].cursorX = PANEL_RES_X;
}

void updateTimeInMessages() {
  struct tm ti;
  if (!getLocalTime(&ti, 0)) return;
  char hm[6];
  strftime(hm, sizeof hm, "%H:%M", &ti);
  for (int i = 0; i < 3; i++) {
    if (rows[i].isImage && !rows[i].isSplit) continue;
    if (rows[i].rawMessage.indexOf("autodate") < 0) continue;
    String t = rows[i].rawMessage;
    if (rows[i].isSplit) { int s = t.indexOf(' '); if (s > 0) t = t.substring(s + 1); }
    t.replace("autodate", hm);
    t = versCp437(t);
    String &cible = rows[i].isSplit ? rows[i].splitText : rows[i].message;
    if (t != cible) { cible = t; calculatePosition(i); }
  }
}

void downloadImageToRow(const String &url, int i) { rows[i].imgAFaire = url; }

// Télécharge les images des rangées. Appelée sans le verrou et sans autre connexion ouverte :
// deux connexions HTTPS à la fois épuisent la mémoire de l'ESP32.
void telechargerImages() {
  for (int i = 0; i < 3; i++) {
    String url;
    { Verrou v; url = rows[i].imgAFaire; rows[i].imgAFaire = ""; }
    if (!url.length()) continue;
    if (serverUrl.startsWith("https://") && url.startsWith("http://")) url.replace("http://", "https://");
    uint16_t *buf = nullptr;
    {
      Requete r;
      int code = r.get(url, 8000);
      int n = code == HTTP_CODE_OK ? r.http.getSize() : -1;
      if (n > 0 && n < 15000) {
        uint8_t *jpg = (uint8_t *)malloc(n);
        if (jpg) {
          size_t lu = r.http.getStreamPtr()->readBytes(jpg, n);
          buf = (uint16_t *)calloc(IMAGE_WIDTH_MAX * IMAGE_HEIGHT, sizeof(uint16_t));
          if (buf && lu == (size_t)n) {
            tempBufferPtr = buf; tempImgW = IMAGE_WIDTH_MAX; tempImgH = IMAGE_HEIGHT;
            TJpgDec.setCallback(memory_output);
            TJpgDec.drawJpg(0, 0, jpg, n);
            tempBufferPtr = nullptr;
          } else if (buf) { free(buf); buf = nullptr; }
          free(jpg);
        }
      }
      char err[80] = "";
      if (code < 0) r.secure.lastError(err, sizeof err);
      Serial.printf("Image rangée %d : %d, %d octets, %s (mémoire %u, bloc %u) %s %s\n", i + 1, code, n, buf ? "ok" : "ÉCHEC",
                    ESP.getFreeHeap(), ESP.getMaxAllocHeap(), err, url.c_str());
    }
    if (!buf) { Verrou v; rows[i].rawMessage = ""; continue; }   // on réessaiera à la prochaine lecture
    Verrou v;
    if (rows[i].imgBuffer) free(rows[i].imgBuffer);
    rows[i].imgBuffer = buf;
  }
}

// Télécharge l'image de notification dans /notif.jpg ; l'affichage la montre 5 s
void downloadNotif(String url) {
  if (serverUrl.startsWith("https://") && url.startsWith("http://")) url.replace("http://", "https://");
  File f = LittleFS.open("/notif.jpg", "w");
  if (!f) return;
  int total = 0;
  {
    Requete r;
    if (r.get(url, 10000) == HTTP_CODE_OK) {
      WiFiClient *s = r.http.getStreamPtr();
      uint8_t buf[256];
      unsigned long t0 = millis();
      while (millis() - t0 < 15000) {
        int c = s->readBytes(buf, sizeof buf);
        if (c <= 0) break;
        f.write(buf, c); total += c;
      }
    }
  }
  f.close();
  if (total > 500) notifPrete = true;
  else LittleFS.remove("/notif.jpg");
}

void updateRow(JsonObject j, int i) {
  if (j.isNull()) return;
  String msg = j["message"] | "";
  int sz = j["size"] | 2;
  if (sz != 1 && sz != 2) sz = 2;
  rows[i].color = dma->color565(j["r"] | 255, j["g"] | 255, j["b"] | 255);
  bool sizeChanged = rows[i].fontSize != sz;
  rows[i].fontSize = sz;
  if (msg.startsWith("http")) {
    if (msg == rows[i].rawMessage) { if (sizeChanged) calculatePosition(i); return; }
    rows[i].rawMessage = msg;
    rows[i].isImage = true;
    int sp = msg.indexOf(' ');
    if (sp > 0) {
      rows[i].isSplit = true;
      rows[i].splitText = versCp437(msg.substring(sp + 1));
      rows[i].message = msg.substring(0, sp);
      downloadImageToRow(rows[i].message, i);
    } else {
      rows[i].isSplit = false;
      rows[i].message = ""; rows[i].splitText = "";
      downloadImageToRow(msg, i);
    }
    updateTimeInMessages();
    calculatePosition(i);
  } else {
    rows[i].isImage = false; rows[i].isSplit = false;
    if (rows[i].imgBuffer) { free(rows[i].imgBuffer); rows[i].imgBuffer = nullptr; }
    if (msg != rows[i].rawMessage) {
      rows[i].rawMessage = msg;
      rows[i].message = versCp437(msg);
      updateTimeInMessages();
      calculatePosition(i);
    } else if (sizeChanged) calculatePosition(i);
  }
}

void appliquerLegacy(JsonObject root) {
  JsonObject fj = root["frame"];
  if (!fj.isNull()) {
    frame.enabled = fj["on"] | false;
    frame.r = fj["r"] | 255; frame.g = fj["g"] | 0; frame.b = fj["b"] | 0;
    frame.mode = fj["mode"] | 1;
    frame.width = constrain((int)(fj["width"] | 1), 1, 3);
    frame.color565 = dma->color565(frame.r, frame.g, frame.b);
  }
  scrollSpeed = root["scroll_speed"] | 35;
  updateRow(root["row1"], 0);
  updateRow(root["row2"], 1);
  updateRow(root["row3"], 2);
}

void drawFrame() {
  if (!frame.enabled || frame.width < 1 || frame.width > 3) return;
  frame.animCounter++;
  int x, y, perim = PANEL_RES_X * 2 + PANEL_RES_Y * 2 - 4;
  uint16_t fc = frame.color565;
  for (int w = 0; w < frame.width; w++) {
    int x1 = w, y1 = w, wr = PANEL_RES_X - 2 * w, hr = PANEL_RES_Y - 2 * w;
    if (w > 0) { dma->drawRect(x1, y1, wr, hr, fc); continue; }
    switch (frame.mode) {
      case 2:
        dma->drawRect(x1 + 1, y1 + 1, wr - 2, hr - 2, 0);
        getPerimeterCoord(frame.animCounter / 2, x, y);
        dma->drawPixel(x, y, fc);
        break;
      case 3: case 4: case 5: case 6: case 7: case 9: case 10:
        for (int i = 0; i < perim; i++) {
          getPerimeterCoord(i, x, y);
          uint16_t col = 0;
          int head = (frame.animCounter / 2) % perim;
          if (frame.mode == 3 || frame.mode == 4) {
            int diff = frame.mode == 3 ? abs(i - head) : head - i;
            if (frame.mode == 3 && i - head > 0) diff = abs(i - head - perim);
            if (frame.mode == 4) { if (diff > 0) diff -= perim; diff = abs(diff); }
            if (diff < 20) {
              int fade = max(0, 255 - diff * 12);
              col = dma->color565(frame.r * fade / 255, frame.g * fade / 255, frame.b * fade / 255);
            }
          } else if (frame.mode == 5) {
            if (i == head || i == (head + perim / 2) % perim) col = fc;
          } else if (frame.mode == 6) {
            int k = (i + frame.animCounter / 4) % 4;
            if (k < 2) col = fc;
          } else if (frame.mode == 9) col = colorWheel(((i * 2) + frame.animCounter) & 0xFF);
          else if (frame.mode == 10) { if ((frame.animCounter / 2) % 2 == 0) col = fc; }
          else if (frame.mode == 7) col = random(0, 50) == 0 ? fc : 0;
          if (col) dma->drawPixel(x, y, col);
        }
        break;
      case 8: {
        float v = (exp(sin(millis() / 1000.0 * PI)) - 0.36787944) * 108.0;
        v = constrain(v, 0, 255);
        dma->drawRect(x1, y1, wr, hr, dma->color565(frame.r * v / 255, frame.g * v / 255, frame.b * v / 255));
        break;
      }
      default: dma->drawRect(x1, y1, wr, hr, fc);
    }
  }
}

void dessinerLegacy() {
  drawFrame();
  for (int i = 0; i < 3; i++) {
    RowData &r = rows[i];
    if (r.isImage) {
      if (!r.imgBuffer) continue;
      int sx = frame.enabled ? frame.width : 0;
      if (r.isSplit) {
        for (int y = 0; y < IMAGE_HEIGHT; y++)
          for (int x = 0; x < 32; x++) dma->drawPixel(sx + x, r.yPos + y, r.imgBuffer[y * IMAGE_WIDTH_MAX + x + 15]);
        dma->setTextColor(r.color); dma->setTextSize(r.fontSize);
        dma->setCursor(r.cursorX, r.yPos + (r.fontSize == 1 ? 3 : 0));
        dma->print(r.splitText);
      } else dma->drawRGBBitmap(sx, r.yPos, r.imgBuffer, IMAGE_WIDTH_MAX, IMAGE_HEIGHT);
      continue;
    }
    if (!r.message.length()) continue;
    dma->setTextColor(r.color); dma->setTextSize(r.fontSize);
    dma->setCursor(r.cursorX, r.yPos + (r.fontSize == 1 ? 3 : 0));
    dma->print(r.message);
    if (r.textWidth > PANEL_RES_X && --r.cursorX < -r.textWidth) r.cursorX = PANEL_RES_X;
  }
}

// ------------------------------------------------------------------ tableau de bord

const char *JOURS[7] = {"dim", "lun", "mar", "mer", "jeu", "ven", "sam"};
const char *MOIS[12] = {"jan", "f\x82v", "mar", "avr", "mai", "juin", "juil", "ao\x96t", "sep", "oct", "nov", "d\x82" "c"};

String bandeau;          // message + actualités, en CP437
int bandeauLargeur = 0, bandeauX = 64, bandeauFinMessage = 0;

void construireBandeau() {   // appelé sous verrou quand le message ou les actualités changent
  String m = versCp437(message);
  String n;
  for (int i = 0; i < nbNouvelles; i++) n += String("   \x07 ") + versCp437(nouvelles[i]);
  bandeau = m.length() ? m + n : (n.length() > 5 ? n.substring(5) : n);
  bandeauFinMessage = m.length() * 6;
  bandeauLargeur = bandeau.length() * 6;
}

void dessinerTemp(int x, int y, const Meteo &m) {
  int t = lround(m.t);
  uint16_t ct = t <= -10 ? dma->color565(120, 170, 255) : t <= 0 ? dma->color565(170, 220, 255)
              : t < 20 ? dma->color565(255, 255, 255) : dma->color565(255, 160, 60);
  String s = String(t);
  dma->setTextColor(ct);
  dma->setCursor(x, y); dma->print(s);
  int dx = x + s.length() * 6;
  dma->drawCircle(dx + 1, y + 1, 1, ct);   // le symbole degré, en 3 px au lieu d'une case de 6
  dma->setTextColor(dma->color565(110, 190, 255));
  dma->setCursor(dx + 5, y); dma->print(String(m.h) + "%");
}

void dessinerDashboard(unsigned long ms) {
  struct tm ti;
  bool heure = getLocalTime(&ti, 0);
  dma->setTextSize(2);
  dma->setTextColor(dma->color565(80, 220, 255));
  if (heure) {
    char hm[6]; strftime(hm, sizeof hm, "%H:%M", &ti);
    dma->setCursor(3, 0);
    dma->print(hm);
  } else { dma->setCursor(3, 0); dma->print("--:--"); }
  dma->setTextSize(1);
  if (heure) {
    String d = String(JOURS[ti.tm_wday]) + " " + ti.tm_mday + " " + MOIS[ti.tm_mon];
    dma->setTextColor(dma->color565(200, 200, 200));
    dma->setCursor((64 - (int)d.length() * 6) / 2 + 1, 17);
    dma->print(d);
  }
  // météo : Bromont et Orford chacun 6 s
  int lieu = (ms / 6000) % 2;
  if (!meteo[lieu].ok && meteo[1 - lieu].ok) lieu = 1 - lieu;
  const Meteo &m = meteo[lieu];
  dma->setTextColor(dma->color565(255, 210, 90));
  dma->setCursor(19, 27); dma->print(LIEU_NOM[lieu]);
  if (m.ok) {
    dessinerIcone(dma, 1, 27, m.code, m.jour, ms);
    dessinerTemp(19, 36, m);
    String c = versCp437(conditionMeteo(m.code));
    dma->setTextColor(dma->color565(170, 170, 170));
    dma->setCursor((64 - (int)c.length() * 6) / 2 + 1, 45);
    dma->print(c);
  } else {
    dma->setTextColor(dma->color565(120, 120, 120));
    dma->setCursor(19, 36); dma->print("...");
  }
  // bandeau défilant : message (sa couleur) puis actualités
  if (bandeauLargeur) {
    if (bandeauLargeur <= 64 && nbNouvelles == 0) bandeauX = (64 - bandeauLargeur) / 2;
    dma->setCursor(bandeauX, 55);
    dma->setTextColor(couleurMessage);
    for (int i = 0; i < (int)bandeau.length(); i++) {
      int x = bandeauX + i * 6;
      if (x > 63) break;
      if (i * 6 == bandeauFinMessage) dma->setTextColor(dma->color565(230, 230, 230));
      if (x > -6) { dma->setCursor(x, 55); dma->write(bandeau[i]); }
    }
    if (bandeauLargeur > 64 || nbNouvelles) {
      if (--bandeauX < -bandeauLargeur) bandeauX = 64;
    }
  }
  if (!serveurOk) dma->drawPixel(63, 0, dma->color565(255, 0, 0));   // point rouge : serveur injoignable
}

// ------------------------------------------------------------------ réseau : serveur

// Ce qui demande une autre connexion (images, alerte, mise à jour) attend que le JSON soit libéré :
// la mémoire de l'ESP32 est trop fragmentée pour une connexion HTTPS pendant que le document est chargé.
String notifAFaire, otaUrl, otaVersion;

bool chargerServeur() {
  Requete r;
  int code = r.get(serverUrl + "/api/v2/panel/" + panelId, 8000);
  if (code != HTTP_CODE_OK) { Serial.printf("Serveur : %d\n", code); return false; }
  r.retenirHttps();
  JsonDocument doc;
  if (deserializeJson(doc, r.http.getStream())) { Serial.println("Serveur : JSON invalide"); return false; }
  r.http.end();   // libère la connexion avant d'en ouvrir d'autres (images, notification)

  String notif = doc["legacy"]["notif"] | "";
  {
    Verrou v;
    revision = doc["rev"] | -1L;
    mode = doc["mode"] | "dashboard";
    luminosite = doc["brightness"] | 150;
    allume = doc["power"] | true;
    intervalle = max(10L, (long)(doc["interval"] | 60)) * 1000UL;
    String msg = doc["message"] | "";
    JsonArray mc = doc["message_color"];
    if (mc.size() == 3) { msgR = mc[0]; msgG = mc[1]; msgB = mc[2]; couleurMessage = dma->color565(msgR, msgG, msgB); }
    for (int i = 0; i < 2; i++) {
      JsonObject w = doc["weather"][i == 0 ? "bromont" : "orford"];
      if (w.isNull()) continue;
      meteo[i].ok = true; meteo[i].t = w["t"]; meteo[i].h = w["h"]; meteo[i].code = w["c"]; meteo[i].jour = (int)(w["d"] | 1);
    }
    JsonArray news = doc["news"];
    bool changeNews = false;
    if (news.size()) {
      int n = min((int)news.size(), 5);
      changeNews = n != nbNouvelles;
      for (int i = 0; i < n; i++) { String s = news[i] | ""; if (s != nouvelles[i]) changeNews = true; nouvelles[i] = s; }
      nbNouvelles = n;
    }
    if (msg != message || changeNews) { message = msg; construireBandeau(); }
    heureOn = doc["legacy"]["opening_time"] | "";
    heureOff = doc["legacy"]["closing_time"] | "";
    if (mode == "rows") appliquerLegacy(doc["legacy"]);
  }

  // le cache sert quand le serveur ne répond plus
  File f = LittleFS.open("/cache.json", "w");
  if (f) {
    JsonDocument c;
    { Verrou v; c["message"] = message; c["r"] = msgR; c["g"] = msgG; c["b"] = msgB; c["on"] = heureOn; c["off"] = heureOff;
      for (int i = 0; i < nbNouvelles; i++) c["news"][i] = nouvelles[i]; }
    serializeJson(c, f);
    f.close();
  }
  if (notif.startsWith("http")) notifAFaire = notif;

  JsonObject ota = doc["ota"];
  if (!ota.isNull()) {
    String ver = ota["version"] | "";
    String url = ota["url"] | "";
    if (ver.length() && ver != FW_VERSION && url.length()) { otaUrl = url; otaVersion = ver; }
  }
  return true;
}

void lireCache() {
  File f = LittleFS.open("/cache.json", "r");
  if (!f) return;
  JsonDocument c;
  if (!deserializeJson(c, f)) {
    Verrou v;
    message = c["message"] | "";
    msgR = c["r"] | 255; msgG = c["g"] | 200; msgB = c["b"] | 0;
    heureOn = c["on"] | ""; heureOff = c["off"] | "";
    if (dma) couleurMessage = dma->color565(msgR, msgG, msgB);
    nbNouvelles = 0;
    for (JsonVariant s : c["news"].as<JsonArray>()) if (nbNouvelles < 5) nouvelles[nbNouvelles++] = s.as<String>();
    construireBandeau();
  }
  f.close();
}

// ------------------------------------------------------------------ réseau : sans serveur

bool chargerMeteoDirect() {
  Requete r;
  if (r.get(METEO_URL, 8000) != HTTP_CODE_OK) return false;
  JsonDocument doc;
  if (deserializeJson(doc, r.http.getStream())) return false;
  Verrou v;
  for (int i = 0; i < 2; i++) {
    JsonObject c = doc[i]["current"];
    if (c.isNull()) continue;
    meteo[i].ok = true; meteo[i].t = c["temperature_2m"]; meteo[i].h = c["relative_humidity_2m"];
    meteo[i].code = c["weather_code"]; meteo[i].jour = (int)(c["is_day"] | 1);
  }
  Serial.println("Météo lue directement (Open-Meteo)");
  return true;
}

String nettoyerTitre(String s) {
  s.replace("<![CDATA[", ""); s.replace("]]>", "");
  s.replace("&amp;", "&"); s.replace("&quot;", "\""); s.replace("&#039;", "'"); s.replace("&apos;", "'");
  s.replace("&lt;", "<"); s.replace("&gt;", ">");
  s.trim();
  return s;
}

bool chargerNouvellesDirect() {
  Requete r;
  int code = r.get(NEWS_URL, 8000);
  if (code != HTTP_CODE_OK) { Serial.printf("Actualités : %d\n", code); return false; }
  WiFiClient *st = r.http.getStreamPtr();
  String xml;
  xml.reserve(12500);
  char buf[512];
  unsigned long t0 = millis();
  while (xml.length() < 12000 && millis() - t0 < 10000) {   // les 5 premiers articles sont dans le début du flux
    int n = st->readBytes(buf, sizeof buf - 1);
    if (n <= 0) break;
    buf[n] = 0;
    xml += buf;
  }
  String trouves[5];
  int nb = 0, pos = xml.indexOf("<item>");
  while (pos >= 0 && nb < 5) {
    int a = xml.indexOf("<title>", pos), b = xml.indexOf("</title>", a);
    if (a < 0 || b < 0) break;
    trouves[nb++] = nettoyerTitre(xml.substring(a + 7, b));
    pos = xml.indexOf("<item>", b);
  }
  if (!nb) return false;
  Verrou v;
  for (int i = 0; i < nb; i++) nouvelles[i] = trouves[i];
  nbNouvelles = nb;
  construireBandeau();
  Serial.printf("%d actualités lues directement (Radio-Canada)\n", nb);
  return true;
}

// ------------------------------------------------------------------ mise à jour OTA

extern "C" bool verifyRollbackLater() { return true; }   // le nouveau firmware doit faire ses preuves

bool firmwareAVerifier() {
  const esp_partition_t *p = esp_ota_get_running_partition();
  esp_ota_img_states_t s;
  return p && esp_ota_get_state_partition(p, &s) == ESP_OK && s == ESP_OTA_IMG_PENDING_VERIFY;
}

void validerFirmware(bool reseauOk) {
  static bool fait = false;
  if (fait) return;
  if (!firmwareAVerifier()) { fait = true; return; }
  if (premierContact || (reseauOk && millis() > 60000)) {
    esp_ota_mark_app_valid_cancel_rollback();
    Serial.println("Nouveau firmware validé");
    fait = true;
  } else if (millis() > 5 * 60000UL) {
    Serial.println("Nouveau firmware sans réseau après 5 min : retour à l'ancien");
    esp_ota_mark_app_invalid_rollback_and_reboot();
  }
}

void miseAJour(const String &urlBin, const String &ver) {
  String url = urlBin;
  if (serverUrl.startsWith("https://") && url.startsWith("http://")) url.replace("http://", "https://");
  Serial.printf("Mise à jour %s -> %s : %s\n", FW_VERSION, ver.c_str(), url.c_str());
  if (firmwareAVerifier()) esp_ota_mark_app_valid_cancel_rollback();   // celui-ci marche, puisqu'il télécharge
  otaPourcent = 0;
  httpUpdate.rebootOnUpdate(false);
  httpUpdate.onProgress([](int fait, int total) { if (total) otaPourcent = fait * 100LL / total; });
  WiFiClient client;
  WiFiClientSecure secure;
  t_httpUpdate_return res;
  if (url.startsWith("https")) { secure.setInsecure(); res = httpUpdate.update(secure, url, FW_VERSION); }
  else res = httpUpdate.update(client, url, FW_VERSION);
  if (res == HTTP_UPDATE_OK) {
    Serial.println("Mise à jour installée, redémarrage");
    otaPourcent = 100;
    delay(800);
    ESP.restart();
  }
  Serial.printf("Mise à jour : échec (%d) %s\n", httpUpdate.getLastError(), httpUpdate.getLastErrorString().c_str());
  otaPourcent = -1;
}

// ------------------------------------------------------------------ tâche réseau (cœur 0)

// Attend un changement de réglages : le serveur répond dès qu'on enregistre le formulaire, sinon après 25 s.
// Renvoie 1 si les réglages ont changé, 0 sinon, -1 si le serveur ne connaît pas /attente (ancien serveur).
int attendreChangement() {
  Requete r;
  int code = r.get(serverUrl + "/api/v2/panel/" + panelId + "/attente?rev=" + String(revision), 32000);
  if (code == 404) return -1;
  if (code != HTTP_CODE_OK) { vTaskDelay(pdMS_TO_TICKS(3000)); return 0; }
  JsonDocument doc;
  if (deserializeJson(doc, r.http.getStream())) return 0;
  long rev = doc["rev"] | -1L;
  return rev != revision ? 1 : 0;
}

void tacheReseau(void *) {
  unsigned long dernierServeur = 0, derniereMeteo = 0, dernieresNouvelles = 0;
  bool debut = true, aRelire = false, attenteDispo = true;
  for (;;) {
    bool wifi = WiFi.status() == WL_CONNECTED;
    validerFirmware(wifi);
    unsigned long ms = millis();
    // sans /attente sur le serveur, on relit toutes les 15 s
    unsigned long periode = attenteDispo ? intervalle : min(intervalle, 15000UL);
    if (wifi && (debut || aRelire || ms - dernierServeur >= periode)) {
      debut = false;
      aRelire = false;
      dernierServeur = ms;
      bool ok = chargerServeur();
      if (ok) { premierContact = true; Serial.println("Serveur : réglages lus"); }
      if (otaUrl.length()) { String u = otaUrl, v = otaVersion; otaUrl = ""; miseAJour(u, v); }
      telechargerImages();
      if (notifAFaire.length()) { String u = notifAFaire; notifAFaire = ""; downloadNotif(u); }
      { Verrou v; serveurOk = ok; }
      if (!ok) {   // serveur hors ligne : le panneau se débrouille seul
        if (!derniereMeteo || ms - derniereMeteo > 10 * 60000UL || !meteo[0].ok) {
          if (chargerMeteoDirect()) derniereMeteo = ms;
        }
        if (!dernieresNouvelles || ms - dernieresNouvelles > 30 * 60000UL || !nbNouvelles) {
          if (chargerNouvellesDirect()) dernieresNouvelles = ms;
        }
      }
    }
    if (wifi && serveurOk && attenteDispo) {
      int r = attendreChangement();
      if (r == 1) { aRelire = true; Serial.println("Réglages changés sur le serveur"); }
      if (r == -1) attenteDispo = false;
    } else {
      vTaskDelay(pdMS_TO_TICKS(500));
    }
  }
}

// ------------------------------------------------------------------ démarrage

WiFiManagerParameter *paramId, *paramServeur;
bool reglagesAEnregistrer = false;

void configModeCallback(WiFiManager *) {
  ecranTexte("WIFI SETUP", "Connect to:", "LedPanel", dma->color565(0, 255, 0));
}

void setup() {
  Serial.begin(115200);
  Serial.printf("\nPanneau LED %s (%s)\n", FW_VERSION, LPFW_MARK);
  verrou = xSemaphoreCreateMutex();
  if (!LittleFS.begin(true)) Serial.println("LittleFS : échec");

  prefs.begin("ledpanel", false);
  panelId = prefs.getString("id", DEFAULT_ID);
  serverUrl = prefs.getString("server", DEFAULT_SERVER);

  setupDisplay();
  ecranTexte("LED PANEL", ("v" FW_VERSION), ("ID " + panelId).c_str(), dma->color565(255, 200, 0));
  lireCache();

  paramId = new WiFiManagerParameter("id", "ID du panneau", panelId.c_str(), 8);
  paramServeur = new WiFiManagerParameter("server", "Serveur", serverUrl.c_str(), 80);
  wm.addParameter(paramId);
  wm.addParameter(paramServeur);
  wm.setSaveParamsCallback([] { reglagesAEnregistrer = true; });
  wm.setSaveConfigCallback([] { reglagesAEnregistrer = true; });
  wm.setAPCallback(configModeCallback);
  wm.setConfigPortalTimeout(180);
  if (!wm.autoConnect("LedPanel")) {   // sans Wi-Fi après 3 min : on recommence
    delay(3000);
    ESP.restart();
  }
  WiFi.setAutoReconnect(true);

  configTzTime(TZ_QUEBEC, "pool.ntp.org", "time.nrc.ca");
  Serial.println("Adresse IP : " + WiFi.localIP().toString());
  wm.startWebPortal();   // le portail reste ouvert 10 min sur l'adresse du panneau (Wi-Fi, ID, serveur)

  xTaskCreatePinnedToCore(tacheReseau, "reseau", 12288, nullptr, 1, nullptr, 0);
}

void enregistrerReglages() {
  reglagesAEnregistrer = false;
  String id = paramId->getValue(), sv = paramServeur->getValue();
  id.trim(); sv.trim();
  while (sv.endsWith("/")) sv.remove(sv.length() - 1);
  if (id.length()) prefs.putString("id", id);
  if (sv.startsWith("http")) prefs.putString("server", sv);
  Serial.println("Réglages enregistrés : ID " + id + ", serveur " + sv + " ; redémarrage");
  delay(500);
  ESP.restart();
}

// Heures d'ouverture : calculées ici, pour que le panneau s'éteigne aussi quand le serveur ne répond pas
int minutesDe(const String &s) {
  int p = s.indexOf(':');
  if (p < 1) return -1;
  return s.substring(0, p).toInt() * 60 + s.substring(p + 1).toInt();
}

bool dansLesHeures() {
  int a = minutesDe(heureOn), b = minutesDe(heureOff);
  struct tm ti;
  if (a < 0 || b < 0 || a == b || !getLocalTime(&ti, 0)) return true;
  int n = ti.tm_hour * 60 + ti.tm_min;
  return a < b ? (n >= a && n < b) : (n >= a || n < b);   // fermeture après minuit
}

// ------------------------------------------------------------------ boucle d'affichage (cœur 1)

void loop() {
  static unsigned long dernierFrame = 0, derniereHeure = 0, portailFin = 600000;
  static bool portail = true;
  static uint8_t lumAppliquee = 0;
  unsigned long ms = millis();

  if (portail) {
    wm.process();
    if (reglagesAEnregistrer) enregistrerReglages();
    if (ms > portailFin) { portail = false; wm.stopWebPortal(); }
  }

  if (notifPrete) {   // image de notification plein écran, 5 s
    Verrou v;
    TJpgDec.setCallback(tft_output);
    dma->fillScreen(0);
    TJpgDec.drawFsJpg(0, 0, "/notif.jpg", LittleFS);
    dma->flipDMABuffer();
    delay(5000);
    LittleFS.remove("/notif.jpg");
    notifPrete = false;
  }

  if (ms - dernierFrame < (unsigned long)scrollSpeed) { delay(1); return; }
  dernierFrame = ms;

  Verrou v;
  uint8_t lum = (allume && dansLesHeures()) ? luminosite : 0;
  if (lum != lumAppliquee) { dma->setBrightness8(lum); lumAppliquee = lum; }
  dma->fillScreen(0);
  if (otaPourcent >= 0) {   // mise à jour en cours
    dma->setTextSize(1);
    dma->setTextColor(dma->color565(255, 200, 0));
    dma->setCursor(5, 14); dma->print("MISE A JOUR");
    dma->drawRect(4, 28, 56, 8, dma->color565(120, 120, 120));
    dma->fillRect(6, 30, 52 * otaPourcent / 100, 4, dma->color565(0, 220, 80));
    dma->setTextColor(dma->color565(255, 255, 255));
    dma->setCursor(24, 42); dma->print(String(otaPourcent) + "%");
  } else if (mode == "rows" && serveurOk) {
    if (ms - derniereHeure > 10000) { updateTimeInMessages(); derniereHeure = ms; }
    dessinerLegacy();
  } else {
    dessinerDashboard(ms);   // aussi quand le serveur ne répond pas
  }
  dma->flipDMABuffer();
}
