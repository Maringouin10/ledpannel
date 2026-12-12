"""Serveur des panneaux LED (ledpanel.duckdns.org) : remplace le flux n8n + le dossier FTP.

Panneaux
- GET /<id>.json            ancien format, généré à la volée (panneaux pas encore mis à jour)
- GET /api/v2/panel/<id>    firmware 2.x : même contenu + météo Bromont/Orford, actualités, OTA
- GET /<icone>.jpg          icônes météo 62x20 (soleil, nuageu, neige, pluiefaible, pluieforte, orage)
- GET /firmware/<fichier>   binaire OTA (en-tête x-MD5, vérifié par l'ESP32)
Personnalisation (publique, comme le formulaire n8n)
- GET /form.html?id=<id>    formulaire ; POST /api/form/<id>
Administration (mot de passe ADMIN_PASSWORD)
- GET /admin                panneaux, firmware OTA, import du CSV de n8n
"""
import asyncio
import csv
import hashlib
import html
import io
import json
import os
import re
import secrets
import time
from datetime import datetime
from pathlib import Path
from zoneinfo import ZoneInfo

import httpx
from fastapi import Depends, FastAPI, File, HTTPException, Request, UploadFile
from fastapi.responses import FileResponse, HTMLResponse, JSONResponse, RedirectResponse, Response
from fastapi.security import HTTPBasic, HTTPBasicCredentials

from .icones import ICONES, icone_jpeg

DATA = Path(os.environ.get("DATA_DIR", "/data"))
FW_DIR = DATA / "firmware"
PANELS_FILE = DATA / "panels.json"
ADMIN_PASSWORD = os.environ.get("ADMIN_PASSWORD", "")
PUBLIC_URL = os.environ.get("PUBLIC_URL", "http://ledpanel.duckdns.org").rstrip("/")
NEWS_RSS = os.environ.get("NEWS_RSS", "https://ici.radio-canada.ca/info/rss/info")
BROMONT_URL = "https://www.bromontmontagne.com/conditions-detaillees/"
TZ = ZoneInfo("America/Toronto")
HERE = Path(__file__).parent

APP_MAX = 0x140000  # taille des emplacements app0 / app1 du panneau
FW_MARK = re.compile(rb"LPFW:(\d+\.\d+\.\d+)\0")

# Villes proposées pour la météo (lat,lon). Les trois premières viennent du formulaire n8n.
VILLES = {
    "montreal": ("Montréal", "45.502,-73.567"),
    "sherbrooke": ("Sherbrooke", "45.404,-71.894"),
    "saint-jean-sur-richelieu": ("Saint-Jean-sur-Richelieu", "45.305,-73.253"),
    "bromont": ("Bromont", "45.3168,-72.6494"),
    "orford": ("Orford", "45.3156,-72.2560"),
    "granby": ("Granby", "45.400,-72.733"),
}
# Le tableau de bord du firmware 2.x montre toujours Bromont et Orford
DASHBOARD = {"bromont": VILLES["bromont"][1], "orford": VILLES["orford"][1]}

# Couleurs du formulaire n8n (format « R.G.B » de la table)
COULEURS = {
    "blanc": "255.255.255", "rouge": "255.0.0", "vert": "0.128.0", "bleu foncée": "0.0.139",
    "mauves": "128.0.128", "bleu pale": "173.216.230", "orange": "255.165.0", "violet": "148.0.211",
    "rose": "255.192.203", "rouge vif": "255.0.0", "jaune": "255.255.0",
}
TYPES = {
    "message": "Message personnalisé", "time": "Heure", "weather": "Température",
    "weather_icon": "Icône météo", "news": "Actualités", "bromont": "Conditions de ski à Bromont",
}

FW_DIR.mkdir(parents=True, exist_ok=True)
app = FastAPI(title="LedPanel", docs_url=None, redoc_url=None)
security = HTTPBasic()
lock = asyncio.Lock()

# Mise à jour instantanée : chaque panneau a un numéro de révision. Un panneau 2.x garde une requête
# /attente ouverte ; elle se termine dès que ce numéro change (formulaire enregistré, firmware publié...).
_DEBUT = int(time.time())
revisions: dict[str, int] = {}
changement = asyncio.Condition()


def revision(pid: str) -> int:
    return revisions.setdefault(pid, _DEBUT)


async def signaler(pid: str | None = None) -> None:
    """Prévient le panneau pid (tous si None) que ses réglages ont changé."""
    async with changement:
        for k in ([pid] if pid else list(set(store["panels"]) | set(revisions))):
            revisions[k] = revision(k) + 1
        changement.notify_all()

# ------------------------------------------------------------------ stockage
# Un panneau garde les colonnes de la table n8n « ledpannel », plus quelques champs du firmware 2.x.

DEFAULT_PANEL = {
    "idpanel": "",
    "type1": "time", "type2": "weather", "type3": "news",
    "txt1": "", "txt2": "", "txt3": "",
    "rgbrow1": "255.255.255", "rgbrow2": "173.216.230", "rgbrow3": "255.165.0",
    "vitesse": "35",
    "rgbframe": "0.0.0",        # 0.0.0 : pas de cadre
    "framestate": "1",          # style du cadre, 1 à 10
    "onhour": "", "offhour": "",  # vide : toujours allumé
    "meteodata": VILLES["bromont"][1],
    # firmware 2.x
    "name": "",
    "mode": "rows",             # rows : les 3 rangées ; dashboard : heure, météo Bromont/Orford, actualités
    "message": "",              # message du bandeau en mode tableau de bord
    "rgbmsg": "255.200.0",      # sa couleur
    "brightness": 150,
    "ota": True,
    "notif": "",
}
CHAMPS = set(DEFAULT_PANEL)


def load_store() -> dict:
    if PANELS_FILE.exists():
        return json.loads(PANELS_FILE.read_text("utf-8"))
    return {"panels": {}, "firmware": None}


def save_store() -> None:
    tmp = PANELS_FILE.with_suffix(".tmp")
    tmp.write_text(json.dumps(store, ensure_ascii=False, indent=2), "utf-8")
    tmp.replace(PANELS_FILE)


def panel_conf(pid: str) -> dict:
    p = {**DEFAULT_PANEL, **store["panels"].get(pid, {}), "idpanel": pid}
    p.pop("seen", None)
    return p


store = load_store()

# ------------------------------------------------------------------ sources : météo, actualités, Bromont

_cache: dict = {}


async def cached(key: str, ttl: int, fetch):
    t, val = _cache.get(key, (0.0, None))
    if val is not None and time.time() - t < ttl:
        return val
    try:
        val = await fetch()
        _cache[key] = (time.time(), val)
    except Exception as e:  # garde la dernière valeur connue
        print(f"{key} : {e!r}")
    return val


async def weather(latlon: str) -> dict | None:
    async def fetch():
        lat, lon = [s.strip() for s in latlon.split(",")]
        url = (f"https://api.open-meteo.com/v1/forecast?latitude={lat}&longitude={lon}"
               "&current=temperature_2m,relative_humidity_2m,weather_code,is_day&timezone=America%2FToronto")
        async with httpx.AsyncClient(timeout=8) as c:
            r = await c.get(url)
            r.raise_for_status()
        cur = r.json()["current"]
        return {"t": round(cur["temperature_2m"], 1), "h": cur["relative_humidity_2m"],
                "c": cur["weather_code"], "d": cur["is_day"]}
    return await cached("meteo " + latlon, 600, fetch)


def clean(s: str) -> str:
    s = re.sub(r"<!\[CDATA\[(.*?)\]\]>", r"\1", s, flags=re.S)
    s = html.unescape(re.sub(r"<[^>]+>", " ", s))
    return re.sub(r"\s+", " ", s).strip()


async def news() -> list[str]:
    async def fetch():
        async with httpx.AsyncClient(timeout=8, follow_redirects=True) as c:
            r = await c.get(NEWS_RSS)
            r.raise_for_status()
        items = re.findall(r"<item>.*?<title>(.*?)</title>", r.text, flags=re.S)
        return [clean(x) for x in items][:5]
    return await cached("news", 900, fetch) or []


async def bromont() -> str:
    """« Village: 17% Lac: 0% Épinettes: 0% surface: Granuleuse epaisseur: 2cm », comme le faisait Gemini."""
    async def fetch():
        async with httpx.AsyncClient(timeout=12, follow_redirects=True,
                                     headers={"User-Agent": "Mozilla/5.0"}) as c:
            r = await c.get(BROMONT_URL)
            r.raise_for_status()
        t = html.unescape(re.sub(r"<script.*?</script>|<style.*?</style>", "", r.text, flags=re.S))
        t = re.sub(r"\s+", " ", re.sub(r"<[^>]+>", " ", t))

        def pct(nom):
            m = re.search(nom + r"\s*(\d+)\s*%", t)
            return m[1] if m else "?"
        a = t.find("Accumulations")
        acc = t[a:t.find("Conditions", a)] if a >= 0 else ""
        # les nombres suivis de « h » ou « jours » sont les périodes (24 h, 48 h, 7 jours), pas des épaisseurs
        cm = max([int(x) for x in re.findall(r"\b(\d+)\b(?!\s*(?:h\b|jours))", acc)] or [0])
        surf = re.search(r"Surface\s+(.+?)\s+Base", t)
        return (f"Village: {pct('Versant du Village')}% Lac: {pct('Versant du Lac')}% "
                f"Épinettes: {pct('Versant des Épinettes')}% surface: {surf[1] if surf else '?'} epaisseur: {cm}cm")
    return await cached("bromont", 1800, fetch) or "Données Bromont non disponibles"


def icone_de(code: int | None) -> str:
    """Les six noms d'icônes de l'ancien flux n8n."""
    if code is None:
        return "nuageu"
    if code in (0, 1):
        return "soleil"
    if code in (2, 3, 45, 48):
        return "nuageu"
    if code in (71, 73, 75, 77, 85, 86):
        return "neige"
    if code >= 95:
        return "orage"
    if code in (65, 67, 82):
        return "pluieforte"
    return "pluiefaible"


# ------------------------------------------------------------------ générateur (l'ancien « Code in JavaScript5 »)

def rgb(s) -> dict:
    p = [int(x) for x in re.findall(r"\d+", str(s or ""))] + [0, 0, 0]
    return {"r": min(p[0], 255), "g": min(p[1], 255), "b": min(p[2], 255)}


def entier(v, defaut: int, lo: int, hi: int) -> int:
    try:
        return max(lo, min(hi, int(float(v))))
    except (TypeError, ValueError):
        return defaut


def allume_maintenant(on: str, off: str) -> bool:
    """Entre l'heure d'ouverture et de fermeture (passe minuit si fermeture < ouverture)."""
    def minutes(s):
        m = re.match(r"^\s*(\d{1,2})[:hH](\d{2})", s or "")
        return int(m[1]) * 60 + int(m[2]) if m else None
    a, b = minutes(on), minutes(off)
    if a is None or b is None or a == b:
        return True
    n = datetime.now(TZ)
    now = n.hour * 60 + n.minute
    return a <= now < b if a < b else now >= a or now < b


ASCII = str.maketrans("éèêëàâäîïôöùûüçÉÈÊÀÂÎÔÙÇ’‘«»–—°", "eeeeaaaiioouuucEEEAAIOUC''\"\"--o")


async def legacy_json(p: dict, ascii_only: bool) -> dict:
    w = await weather(p["meteodata"] or VILLES["bromont"][1])

    async def message_de(n: int) -> str:
        t = str(p[f"type{n}"] or "message").lower()
        if t == "time":
            return "autodate"
        if t == "weather":
            return f"T:{round(w['t'])}" if w else "T:??"
        if t == "news":
            return " - ".join(await news()) or "Pas de nouvelles"
        if t == "weather_icon":
            return f"{PUBLIC_URL}/{icone_de(w['c'] if w else None)}.jpg"
        if t == "bromont":
            return await bromont()
        return p[f"txt{n}"] or ""

    rows = {}
    for n in (1, 2, 3):
        msg = await message_de(n)
        if ascii_only:  # l'ancien firmware n'affiche pas les accents
            msg = msg.translate(ASCII)
        rows[f"row{n}"] = {"message": msg, **rgb(p[f"rgbrow{n}"]), "size": 2}
    fr = rgb(p["rgbframe"])
    return {
        "power": allume_maintenant(p["onhour"], p["offhour"]),
        "interval": 10,   # les panneaux d'origine relisent toutes les 10 s (leur minimum)
        "opening_time": p["onhour"], "closing_time": p["offhour"],
        "scroll_speed": entier(p["vitesse"], 35, 0, 1000),
        "notif": p["notif"],
        "frame": {"on": any(fr.values()), "mode": entier(p["framestate"], 1, 1, 10), **fr, "width": 1},
        **rows,
    }


def note_visit(pid: str, request: Request, fw: str) -> None:
    store["panels"].setdefault(pid, {})["seen"] = {
        "at": int(time.time()), "ip": request.client.host if request.client else "",
        "fw": fw or "ancien", "mac": request.headers.get("x-mac", "")}


def take_notif(pid: str) -> None:
    if store["panels"].get(pid, {}).get("notif"):  # une notification ne s'affiche qu'une fois
        store["panels"][pid]["notif"] = ""


def version_tuple(v: str) -> tuple:
    try:
        return tuple(int(x) for x in v.split("."))
    except ValueError:
        return (0,)


# ------------------------------------------------------------------ routes des panneaux

@app.get("/api/v2/panel/{pid}")
async def panel_v2(pid: str, request: Request):
    fw = request.headers.get("x-fw-version", "")
    async with lock:
        p = panel_conf(pid)
        note_visit(pid, request, fw)
        take_notif(pid)
        save_store()
    legacy = await legacy_json(p, ascii_only=False)
    ota = None
    f = store.get("firmware")
    if p["ota"] and f and version_tuple(f["version"]) > version_tuple(fw or "0"):
        ota = {"version": f["version"], "url": f"{PUBLIC_URL}/firmware/{f['file']}", "md5": f["md5"]}
    return {
        "id": pid, "rev": revision(pid), "name": p["name"], "mode": p["mode"], "brightness": p["brightness"],
        "power": legacy["power"], "interval": 60,
        "message": p["message"] or p["txt1"], "message_color": list(rgb(p["rgbmsg"]).values()),
        "weather": {k: await weather(v) for k, v in DASHBOARD.items()},
        "news": await news(), "legacy": legacy, "ota": ota, "time": int(time.time()),
    }


@app.get("/api/v2/panel/{pid}/attente")
async def panel_attente(pid: str, rev: int = -1):
    """Répond dès que la révision du panneau n'est plus « rev », ou au bout de 25 s."""
    async with changement:
        try:
            await asyncio.wait_for(changement.wait_for(lambda: revision(pid) != rev), 25)
        except asyncio.TimeoutError:
            pass
    return {"rev": revision(pid)}


@app.get("/firmware/{name}")
async def firmware_file(name: str):
    path = FW_DIR / Path(name).name
    if not path.exists():
        raise HTTPException(404)
    return FileResponse(path, media_type="application/octet-stream",
                        headers={"x-MD5": hashlib.md5(path.read_bytes()).hexdigest()})


@app.get("/health")
async def health():
    return {"ok": True}


# ------------------------------------------------------------------ formulaire public

@app.get("/")
async def accueil():
    return RedirectResponse("/form.html")


@app.get("/form.html", response_class=HTMLResponse)
async def form_page():
    return (HERE / "form.html").read_text("utf-8")


@app.get("/api/form/{pid}")
async def form_get(pid: str):
    p = panel_conf(pid)
    p.pop("notif", None)
    return {"panel": p, "known": pid in store["panels"], "villes": {k: v[0] for k, v in VILLES.items()},
            "ville": next((k for k, v in VILLES.items() if v[1] == p["meteodata"]), ""),
            "couleurs": COULEURS, "types": TYPES}


@app.post("/api/form/{pid}")
async def form_post(pid: str, request: Request):
    if not re.fullmatch(r"[A-Za-z0-9_-]{1,16}", pid):
        raise HTTPException(400, "ID de panneau invalide")
    body = await request.json()
    out = {}  # seuls les champs envoyés changent
    for n in (1, 2, 3):
        if f"type{n}" in body:
            out[f"type{n}"] = body[f"type{n}"] if body[f"type{n}"] in TYPES else "message"
        if f"txt{n}" in body:
            out[f"txt{n}"] = str(body[f"txt{n}"])[:300]
    for k in ("rgbrow1", "rgbrow2", "rgbrow3", "rgbframe", "rgbmsg"):
        if k in body:
            out[k] = "%d.%d.%d" % tuple(rgb(body[k]).values())
    if "framestate" in body:
        out["framestate"] = str(entier(body["framestate"], 1, 1, 10))
    if "vitesse" in body:
        out["vitesse"] = str(entier(body["vitesse"], 35, 0, 1000))
    for k in ("onhour", "offhour"):
        if k in body:
            v = str(body[k]).strip()
            out[k] = v if re.fullmatch(r"\d{1,2}:\d{2}", v) else ""
    if body.get("ville") in VILLES:
        out["meteodata"] = VILLES[body["ville"]][1]
    if "mode" in body:
        out["mode"] = "dashboard" if body["mode"] == "dashboard" else "rows"
    for k, n in (("message", 300), ("name", 40)):
        if k in body:
            out[k] = str(body[k])[:n]
    async with lock:
        store["panels"].setdefault(pid, {}).update(out)
        save_store()
    await signaler(pid)
    return {"ok": True, "preview": await legacy_json(panel_conf(pid), ascii_only=False)}


# ------------------------------------------------------------------ administration

def admin(cred: HTTPBasicCredentials = Depends(security)):
    if not ADMIN_PASSWORD:
        raise HTTPException(503, "ADMIN_PASSWORD n'est pas défini dans docker-compose.yml")
    if not secrets.compare_digest(cred.password.encode(), ADMIN_PASSWORD.encode()):
        raise HTTPException(401, headers={"WWW-Authenticate": "Basic"})
    return True


@app.get("/admin", response_class=HTMLResponse)
async def admin_page(_=Depends(admin)):
    return (HERE / "admin.html").read_text("utf-8")


@app.get("/admin/api/state")
async def admin_state(_=Depends(admin)):
    return {"panels": {k: panel_conf(k) | {"seen": v.get("seen", {})} for k, v in store["panels"].items()},
            "firmware": store.get("firmware"), "news": await news(), "bromont": await bromont(),
            "weather": {k: await weather(v) for k, v in DASHBOARD.items()}}


@app.patch("/admin/api/panel/{pid}")
async def admin_patch_panel(pid: str, request: Request, _=Depends(admin)):
    body = {k: v for k, v in (await request.json()).items() if k in CHAMPS and k != "idpanel"}
    async with lock:
        store["panels"].setdefault(pid, {}).update(body)
        save_store()
    await signaler(pid)
    return {"ok": True}


@app.delete("/admin/api/panel/{pid}")
async def admin_delete_panel(pid: str, _=Depends(admin)):
    async with lock:
        store["panels"].pop(pid, None)
        save_store()
    return {"ok": True}


def importer_csv(text: str) -> list[str]:
    """L'export CSV de la table n8n « ledpannel » (colonnes idpanel, type1..3, txt1..3, rgbrow1..3...)."""
    lus = []
    for row in csv.DictReader(io.StringIO(text)):
        row = {(k or "").strip(): (v or "").strip() for k, v in row.items()}
        pid = row.get("idpanel", "")
        if pid.endswith(".0"):
            pid = pid[:-2]
        if not pid:
            continue
        vals = {k: v for k, v in row.items() if k in CHAMPS and k not in ("idpanel", "seen") and v != ""}
        if not vals.get("vitesse") and row.get("speed"):
            vals["vitesse"] = row["speed"]
        for k in ("onhour", "offhour"):  # « 7:00 » -> « 07:00 » (format du champ horaire du formulaire)
            m = re.fullmatch(r"(\d{1,2})[:hH](\d{2})", vals.get(k, ""))
            if m:
                vals[k] = f"{int(m[1]):02d}:{m[2]}"
        # Dans la table n8n, le style du cadre est dans « framemode » ; « framestate » n'y vaut que 1 (cadre actif)
        if "framemode" in row:
            mode = entier(row["framemode"], 0, 0, 10)
            vals["framestate"] = str(mode or 1)
        store["panels"].setdefault(pid, {}).update(vals)
        lus.append(pid)
    return lus


@app.post("/admin/api/import")
async def admin_import(file: UploadFile = File(...), _=Depends(admin)):
    text = (await file.read()).decode("utf-8-sig")
    async with lock:
        lus = importer_csv(text)
        save_store()
    await signaler()
    return {"importes": lus}


@app.post("/admin/api/firmware")
async def admin_firmware(file: UploadFile = File(...), _=Depends(admin)):
    data = await file.read()
    if not data or data[0] != 0xE9:
        raise HTTPException(400, "Ce n'est pas un firmware ESP32 (.ino.bin)")
    if len(data) > APP_MAX:
        raise HTTPException(400, f"Trop gros : {len(data)} octets, maximum {APP_MAX}")
    m = FW_MARK.search(data)
    if not m:
        raise HTTPException(400, "Pas de version LPFW dans ce fichier : ce n'est pas un firmware de panneau 2.x")
    version = m.group(1).decode()
    name = f"ledpanel-{version}.bin"
    (FW_DIR / name).write_bytes(data)
    async with lock:
        store["firmware"] = {"version": version, "file": name, "md5": hashlib.md5(data).hexdigest(),
                             "size": len(data), "at": int(time.time())}
        save_store()
    await signaler()   # les panneaux 2.x voient la mise à jour tout de suite
    return store["firmware"]


@app.delete("/admin/api/firmware")
async def admin_firmware_off(_=Depends(admin)):
    async with lock:
        store["firmware"] = None
        save_store()
    await signaler()
    return {"ok": True}


# ------------------------------------------------------------------ /<nom>.jpg et /<id>.json (à la fin : routes « attrape-tout »)

@app.get("/{name}.jpg")
async def icone(name: str):
    if name not in ICONES:
        raise HTTPException(404)
    return Response(icone_jpeg(name), media_type="image/jpeg", headers={"Cache-Control": "max-age=86400"})


@app.get("/{pid}.json")
async def panel_legacy(pid: str, request: Request):
    """Le JSON que lisaient les panneaux v0.9 (avant : écrit par n8n sur le FTP toutes les 2 h)."""
    async with lock:
        if pid not in store["panels"]:
            raise HTTPException(404)
        p = panel_conf(pid)
        note_visit(pid, request, request.headers.get("x-fw-version", ""))
        take_notif(pid)
        save_store()
    return JSONResponse(await legacy_json(p, ascii_only=True))
