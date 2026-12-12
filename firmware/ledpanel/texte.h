// Conversion UTF-8 -> police intégrée d'Adafruit GFX (page de code 437, avec cp437(true)).
// Les accents français ont presque tous leur caractère ; les autres sont remplacés par la lettre simple.
#pragma once
#include <Arduino.h>

inline char cp437De(uint32_t c) {
  switch (c) {
    case 0xE9: return 0x82;  case 0xE8: return 0x8A;  case 0xEA: return 0x88;  case 0xEB: return 0x89;  // é è ê ë
    case 0xE0: return 0x85;  case 0xE2: return 0x83;  case 0xE4: return 0x84;                          // à â ä
    case 0xEE: return 0x8C;  case 0xEF: return 0x8B;                                                   // î ï
    case 0xF4: return 0x93;  case 0xF6: return 0x94;                                                   // ô ö
    case 0xF9: return 0x97;  case 0xFB: return 0x96;  case 0xFC: return 0x81;                          // ù û ü
    case 0xE7: return 0x87;  case 0xC7: return 0x80;  case 0xC9: return 0x90;                          // ç Ç É
    case 0xB0: return 0xF8;                                                                            // °
    case 0xC0: case 0xC2: return 'A';  case 0xC8: case 0xCA: case 0xCB: return 'E';
    case 0xCE: case 0xCF: return 'I';  case 0xD4: return 'O';  case 0xD9: case 0xDB: return 'U';
    case 0x2018: case 0x2019: case 0x2032: return '\'';
    case 0x201C: case 0x201D: case 0xAB: case 0xBB: return '"';
    case 0x2013: case 0x2014: case 0x2212: return '-';
    case 0x2026: return '.';
    case 0xA0: case 0x202F: case 0x2009: return ' ';
    case 0x20AC: return 'E';
  }
  return c < 0x80 ? (char)c : '?';
}

inline String versCp437(const String &s) {
  String out;
  out.reserve(s.length());
  const uint8_t *p = (const uint8_t *)s.c_str();
  while (*p) {
    uint32_t c = *p++;
    int suite = 0;
    if (c >= 0xF0) { c &= 0x07; suite = 3; }
    else if (c >= 0xE0) { c &= 0x0F; suite = 2; }
    else if (c >= 0xC0) { c &= 0x1F; suite = 1; }
    else if (c >= 0x80) continue;   // octet isolé : ignoré
    while (suite-- && (*p & 0xC0) == 0x80) c = (c << 6) | (*p++ & 0x3F);
    if (c == 0x2026) { out += "..."; continue; }
    out += cp437De(c);
  }
  return out;
}
