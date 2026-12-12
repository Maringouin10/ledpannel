// Icônes météo 16x16 dessinées au trait, d'après le code WMO d'Open-Meteo
#pragma once
#include <ESP32-HUB75-MatrixPanel-I2S-DMA.h>

enum Ciel { C_SOLEIL, C_PEU_NUAGEUX, C_NUAGES, C_BROUILLARD, C_PLUIE, C_NEIGE, C_VERGLAS, C_ORAGE };

inline Ciel cielDe(int code) {
  if (code == 0 || code == 1) return C_SOLEIL;
  if (code == 2) return C_PEU_NUAGEUX;
  if (code == 3) return C_NUAGES;
  if (code == 45 || code == 48) return C_BROUILLARD;
  if (code == 56 || code == 57 || code == 66 || code == 67) return C_VERGLAS;
  if ((code >= 71 && code <= 77) || code == 85 || code == 86) return C_NEIGE;
  if (code >= 95) return C_ORAGE;
  return C_PLUIE;   // 51-55, 61-65, 80-82
}

// 10 caractères au plus : la largeur du panneau
inline const char *conditionMeteo(int code) {
  switch (code) {
    case 0: return "Ciel clair";
    case 1: return "Dégagé";
    case 2: return "Éclaircies";
    case 3: return "Couvert";
    case 45: case 48: return "Brouillard";
    case 51: case 53: case 55: return "Bruine";
    case 56: case 57: case 66: case 67: return "Verglas";
    case 61: case 63: return "Pluie";
    case 65: return "Déluge";
    case 71: case 73: case 77: return "Neige";
    case 75: return "Bordée";
    case 80: case 81: case 82: return "Averses";
    case 85: case 86: return "Neige";
    case 95: case 96: case 99: return "Orage";
  }
  return "";
}

inline void nuage(MatrixPanel_I2S_DMA *d, int x, int y, uint16_t c) {
  d->fillCircle(x + 5, y + 9, 3, c);
  d->fillCircle(x + 9, y + 7, 4, c);
  d->fillCircle(x + 12, y + 10, 2, c);
  d->fillRect(x + 4, y + 10, 10, 3, c);
}

inline void soleil(MatrixPanel_I2S_DMA *d, int cx, int cy, int r, uint16_t c) {
  d->fillCircle(cx, cy, r, c);
  int l = r + 2, k = r + 1;
  d->drawLine(cx, cy - l - 1, cx, cy - l, c); d->drawLine(cx, cy + l, cx, cy + l + 1, c);
  d->drawLine(cx - l - 1, cy, cx - l, cy, c); d->drawLine(cx + l, cy, cx + l + 1, cy, c);
  d->drawPixel(cx - k - 1, cy - k - 1, c); d->drawPixel(cx + k + 1, cy - k - 1, c);
  d->drawPixel(cx - k - 1, cy + k + 1, c); d->drawPixel(cx + k + 1, cy + k + 1, c);
}

inline void lune(MatrixPanel_I2S_DMA *d, int cx, int cy, int r, uint16_t c) {
  d->fillCircle(cx, cy, r, c);
  d->fillCircle(cx + r / 2 + 1, cy - r / 2, r - 1, 0);
}

inline void dessinerIcone(MatrixPanel_I2S_DMA *d, int x, int y, int code, bool jour, unsigned long ms) {
  uint16_t jaune = d->color565(255, 200, 0), lunec = d->color565(220, 220, 170);
  uint16_t blanc = d->color565(210, 210, 220), gris = d->color565(120, 120, 135);
  uint16_t bleu = d->color565(60, 140, 255);
  int f = (ms / 250) % 4;   // petite animation : gouttes et flocons qui tombent
  switch (cielDe(code)) {
    case C_SOLEIL:
      if (jour) soleil(d, x + 8, y + 8, 3, jaune); else lune(d, x + 7, y + 8, 5, lunec);
      break;
    case C_PEU_NUAGEUX:
      if (jour) soleil(d, x + 5, y + 5, 2, jaune); else lune(d, x + 5, y + 5, 4, lunec);
      nuage(d, x + 1, y + 2, blanc);
      break;
    case C_NUAGES:
      nuage(d, x - 1, y - 2, gris);
      nuage(d, x + 1, y + 1, blanc);
      break;
    case C_BROUILLARD:
      for (int i = 0; i < 4; i++) d->drawFastHLine(x + 1 + (i % 2) * 2, y + 3 + i * 3, 12, gris);
      break;
    case C_PLUIE: case C_VERGLAS:
      nuage(d, x + 1, y - 2, cielDe(code) == C_VERGLAS ? blanc : gris);
      for (int i = 0; i < 3; i++) {
        int gy = y + 11 + (f + i) % 4;
        d->drawLine(x + 4 + i * 4, gy, x + 3 + i * 4, gy + 1, cielDe(code) == C_VERGLAS ? d->color565(160, 220, 255) : bleu);
      }
      break;
    case C_NEIGE:
      nuage(d, x + 1, y - 2, blanc);
      for (int i = 0; i < 3; i++) d->drawPixel(x + 4 + i * 4, y + 11 + (f + i * 2) % 5, d->color565(255, 255, 255));
      break;
    case C_ORAGE:
      nuage(d, x + 1, y - 2, gris);
      if (f != 3) {
        d->drawLine(x + 9, y + 10, x + 7, y + 13, jaune);
        d->drawLine(x + 7, y + 13, x + 10, y + 13, jaune);
        d->drawLine(x + 10, y + 13, x + 8, y + 16, jaune);
      }
      break;
  }
}
