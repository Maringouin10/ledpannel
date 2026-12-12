# Panneaux LED

Serveur Docker des panneaux LED 64×64 (HUB75 + ESP32) de `ledpanel.duckdns.org`, et leur firmware.

Il remplace l'ancien montage : le flux n8n (formulaire, Gemini, FTP vers le Synology), qui écrivait `/<id>.json` toutes les 2 h.
Maintenant, le conteneur calcule le JSON à chaque demande d'un panneau.

## Ce que fait le serveur

| Adresse | Pour qui | Contenu |
|---|---|---|
| `/form.html?id=2` | les gens | formulaire de personnalisation d'un panneau (remplace le formulaire n8n) |
| `/<id>.json` | panneaux d'origine (v0.9) | le même JSON qu'avant : `row1..3`, `frame`, `scroll_speed`, `power`… |
| `/api/v2/panel/<id>` | panneaux 2.x | le même contenu, plus la météo de Bromont et d'Orford, les actualités et la mise à jour OTA |
| `/<icone>.jpg` | panneaux | icônes météo 62×20 : `soleil`, `nuageu`, `neige`, `pluiefaible`, `pluieforte`, `orage` |
| `/admin` | toi (mot de passe) | état des panneaux (version, signal Wi-Fi, durée de marche), alerte à tous, firmware OTA, import du CSV de n8n |

Les anciens liens n8n (`/form.html?id%20du%20panneau%20(écrit%20a%20l'arriere)=2`) marchent toujours.

### Contenu des rangées

Le formulaire propose, pour chacune des 3 rangées :

| Choix | Ce que le panneau affiche |
|---|---|
| Message personnalisé | le texte saisi |
| Heure | `autodate`, que le panneau remplace par l'heure |
| Date | au choix : `samedi 12 décembre`, `sam 12 déc`, `12/12/2026` ou `2026-12-12` |
| Température | `T:-3`, dans la ville choisie (Montréal, Sherbrooke, Saint-Jean-sur-Richelieu, Bromont, Orford, Granby) |
| Météo détaillée | `-3°C ressenti -8° vent 20 km/h Neige` |
| Icône météo | l'URL de l'icône du temps actuel |
| Icône météo + température | la rangée coupée en deux : l'icône à gauche, la température à droite (`-3°`, ou `-12` en plus petit si ça ne tient pas) |
| Prévisions de demain | `Demain -10°/-2° Neige 80% précip.` |
| Lever et coucher du soleil | `Lever 07:20 Coucher 16:07` |
| Compte à rebours | à partir de `2026-12-25 Noël` dans le champ texte : `Noël dans 13 j`, puis `dans 5 h 12`, puis `c'est le jour !` |
| Actualités | les 5 premières manchettes de Radio-Canada |
| Conditions de ski | au choix :<br>**Bromont** : `Village: 17% Lac: 0% Épinettes: 0% surface: Granuleuse epaisseur: 2cm` (bromontmontagne.com)<br>**Mont-Orford** : `Pistes: 2/43 Remontées: 3/7 Ouvert: 8% surface: Neige damée accumulation: 12cm` (montorford.com) |
| Dicton du jour | un dicton différent chaque jour |

Chaque rangée météo (température, météo détaillée, icône, prévisions, soleil) choisit **sa propre ville** : une rangée peut montrer Bromont et la suivante Orford. Sans choix, c'est la ville du panneau.

Le formulaire règle aussi :
- la couleur de chaque rangée, la vitesse de défilement et le cadre (couleur et style 1 à 10) ;
- les heures d'ouverture et de fermeture : en dehors, le panneau est éteint ;
- la luminosité de jour et de nuit, avec les heures de la nuit (panneaux 2.x).

Il montre aussi **ce que le panneau affiche en ce moment** : le vrai texte de chaque rangée, et si le panneau est allumé.

### Alertes instantanées

Dans le formulaire, ou dans `/admin` pour tous les panneaux d'un coup, tu tapes un texte court et tu choisis une couleur. Le serveur en fait une image plein écran 64×64 (texte le plus grand possible, accents compris), que le panneau affiche 5 secondes, une seule fois.

Les panneaux 2.x la montrent tout de suite, les panneaux d'origine dans les 10 s. Ça passe par le champ `notif` du JSON, que les panneaux d'origine comprennent déjà.

Sources de données, sans clé d'API : la météo vient d'[Open-Meteo](https://open-meteo.com), les actualités du flux RSS de Radio-Canada. Les réponses sont gardées en cache 10 à 30 minutes.

## Installation sur le serveur

```bash
git clone git@github.com:Maringouin10/ledpannel.git
cd ledpannel
nano docker-compose.yml        # change ADMIN_PASSWORD
docker compose up -d --build
```

Dans le proxy (openresty / Nginx Proxy Manager), fais pointer `ledpanel.duckdns.org` vers le port `8006` de cette machine.

**Ne force pas le HTTPS** (« Force SSL ») sur ce domaine tant qu'il reste des panneaux d'origine : ils lisent `http://ledpanel.duckdns.org/` en HTTP simple et ne suivent pas la redirection. Les panneaux 2.0.3 et plus la suivent, et passent en HTTPS d'eux-mêmes. La page `/admin` peut toujours passer par HTTPS si tu y accèdes en `https://`.

Les données sont dans `./data` : `panels.json` pour les réglages, `firmware/` pour les binaires OTA. C'est le dossier à sauvegarder.

Pour une mise à jour du serveur :

```bash
git pull && docker compose up -d --build
```

### Reprendre les panneaux de n8n

1. Dans n8n, exporte la table **ledpannel** en CSV.
2. Ouvre `/admin`, section « Importer les panneaux de n8n », et envoie le fichier.

Les colonnes `idpanel`, `type1-3`, `txt1-3`, `rgbrow1-3`, `vitesse`, `rgbframe`, `framestate`, `onhour`, `offhour` et `meteodata` sont reprises telles quelles.

## Firmware 2.x (`firmware/ledpanel`)

Un seul binaire sert à tous les panneaux : l'ID et l'adresse du serveur sont enregistrés dans le panneau.

- **Avec le serveur :** le panneau lit `/api/v2/panel/<id>`, puis garde une requête `/attente` ouverte : le serveur y répond dès qu'on enregistre le formulaire ou qu'on publie un firmware, donc le changement arrive en une seconde environ. Sans changement, il relit tout chaque minute (météo, actualités). Les panneaux d'origine relisent `/<id>.json` toutes les 10 s. Il affiche soit les 3 rangées (comme avant), soit le **tableau de bord** : heure, date, météo de Bromont et d'Orford (icône, température, humidité, conditions), puis le message et les actualités qui défilent.
- **Serveur hors ligne :** le panneau passe seul au tableau de bord. Il prend l'heure par NTP, la météo chez Open-Meteo et les actualités chez Radio-Canada, et garde le dernier message reçu. Un point rouge en haut à droite le signale.
- **Mise à jour OTA :** publie un `.bin` dans `/admin`. Chaque panneau 2.x plus ancien le télécharge, vérifie son MD5, l'installe et redémarre. S'il ne retrouve pas le réseau dans les 5 minutes, il revient seul à l'ancien firmware.
- **Wi-Fi, ID et serveur :** sans Wi-Fi connu, le panneau ouvre le réseau **LedPanel**. Une fois connecté, son portail reste ouvert 10 minutes à son adresse IP. On peut y changer le Wi-Fi, l'ID du panneau et l'adresse du serveur.

### Compiler et publier

```bash
firmware/ledpanel/compiler.sh     # crée firmware/ledpanel/build/ledpanel.ino.bin
```

Le script ajoute des options qui retirent le débogage de WiFiManager. Sans elles, le binaire dépasse la place d'une partition OTA (1,25 Mo, schéma « Default 4MB with spiffs »). Dans l'IDE Arduino, la compilation échoue donc de quelques centaines d'octets : passe par le script.

Avant de publier, augmente `FW_VERSION` dans `ledpanel.ino`. Le serveur lit ce numéro dans le binaire, grâce au marqueur `LPFW:`. Les panneaux s'en servent pour savoir s'ils sont à jour.

### Première installation sur un panneau d'origine

Les panneaux v0.9 ne savent pas se mettre à jour seuls : il faut les flasher une fois par USB. Le Wi-Fi enregistré est conservé.

```bash
BOOT=~/Library/Arduino15/packages/esp32/hardware/esp32/3.3.3/tools/partitions/boot_app0.bin
cd firmware/ledpanel/build
python3 -m esptool --port /dev/cu.usbserial-110 --baud 115200 write_flash -z \
  0x1000 ledpanel.ino.bootloader.bin 0x8000 ledpanel.ino.partitions.bin 0xe000 "$BOOT" 0x10000 ledpanel.ino.bin
```

Reste à 115200 bauds : la liaison USB de ces cartes perd des données à plus haute vitesse.

Ensuite, si le panneau n'est pas le n° 2, ouvre `http://<ip-du-panneau>/param` dans les 10 minutes qui suivent son démarrage et règle son ID.

Brochage HUB75 : R1 25, G1 26, B1 27, R2 14, G2 12, B2 13, A 23, B 19, C 5, D 17, E 18, CLK 16, LAT 4, OE 15.
