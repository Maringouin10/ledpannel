"""Icônes météo 62x20 pour les rangées « weather_icon » (l'ESP32 les télécharge en JPEG).

Les noms sont ceux de l'ancien flux n8n : soleil, nuageu, neige, pluiefaible, pluieforte, orage.
Dessinées au pixel près sur fond noir, sans anticrénelage (le panneau efface les pixels trop sombres).
"""
import io
from functools import lru_cache

from PIL import Image, ImageDraw

ICONES = ("soleil", "nuageu", "neige", "pluiefaible", "pluieforte", "orage", "default_icon")

JAUNE, BLANC, GRIS = (255, 200, 0), (220, 220, 230), (130, 130, 145)
BLEU, BLEU_PALE = (50, 130, 255), (150, 210, 255)


def _nuage(d: ImageDraw.ImageDraw, x: int, y: int, c) -> None:
    d.ellipse((x, y + 5, x + 9, y + 13), fill=c)
    d.ellipse((x + 5, y + 1, x + 16, y + 12), fill=c)
    d.ellipse((x + 12, y + 6, x + 20, y + 13), fill=c)
    d.rectangle((x + 4, y + 9, x + 17, y + 13), fill=c)


def _soleil(d: ImageDraw.ImageDraw, cx: int, cy: int, r: int) -> None:
    d.ellipse((cx - r, cy - r, cx + r, cy + r), fill=JAUNE)
    l = r + 2
    for dx, dy in ((0, -1), (0, 1), (-1, 0), (1, 0)):
        d.line((cx + dx * l, cy + dy * l, cx + dx * (l + 2), cy + dy * (l + 2)), fill=JAUNE)
    k = r + 1
    for dx, dy in ((-1, -1), (1, -1), (-1, 1), (1, 1)):
        d.line((cx + dx * k, cy + dy * k, cx + dx * (k + 1), cy + dy * (k + 1)), fill=JAUNE)


@lru_cache(maxsize=None)
def icone_jpeg(nom: str) -> bytes:
    img = Image.new("RGB", (62, 20), (0, 0, 0))
    d = ImageDraw.Draw(img)
    x = 20  # icône de 22 px centrée
    if nom == "soleil":
        _soleil(d, 31, 10, 5)
    elif nom == "nuageu" or nom == "default_icon":
        _soleil(d, x + 15, 6, 3)
        _nuage(d, x, 4, BLANC)
    elif nom == "neige":
        _nuage(d, x, 0, BLANC)
        for px, py in ((x + 4, 16), (x + 9, 18), (x + 14, 16), (x + 19, 18)):
            d.line((px - 1, py, px + 1, py), fill=BLANC)
            d.line((px, py - 1, px, py + 1), fill=BLANC)
    elif nom in ("pluiefaible", "pluieforte"):
        _nuage(d, x, 0, GRIS)
        gouttes = (x + 5, x + 11, x + 17) if nom == "pluiefaible" else (x + 3, x + 7, x + 11, x + 15, x + 19)
        for i, px in enumerate(gouttes):
            y0 = 15 + (i % 2)
            d.line((px, y0, px - 1, y0 + 3 if nom == "pluieforte" else y0 + 2), fill=BLEU)
    elif nom == "orage":
        _nuage(d, x, 0, GRIS)
        d.polygon([(x + 11, 13), (x + 7, 17), (x + 10, 17), (x + 8, 20), (x + 14, 15), (x + 11, 15), (x + 13, 13)], fill=JAUNE)
    buf = io.BytesIO()
    img.save(buf, "JPEG", quality=95, subsampling=0)  # baseline : TJpg_Decoder ne lit pas le progressif
    return buf.getvalue()
