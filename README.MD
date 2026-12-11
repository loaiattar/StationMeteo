# Station météo ESP32

Station qui mesure la température et l'humidité, les affiche sur 6 LED et les publie en MQTT vers le hub de la classe (spec v1.0).

Ce README explique **comment configurer la station à partir de zéro**, **ce que montrent les LED** et **ce que fait le bouton**.

---

## 1. Matériel et câblage

- ESP32 DevKit, DHT22, 6 LED avec résistances de 220 Ω, 1 bouton poussoir.
- Le TP demande un DHT11 ; cette station utilise un DHT22. **À COMPLÉTER : le prof l'a-t-il accepté ?**

| Élément | Broche ESP32 |
|---|---|
| LED température : bleue / verte / rouge | GPIO 14 / 12 / 32 |
| LED humidité : bleue / verte / rouge | GPIO 4 / 18 / 16 |
| Bouton (autre patte à GND, pull-up interne) | GPIO 27 |
| DHT22 data / VCC / GND | GPIO 25 / 3V3 / GND |

Le schéma Wokwi (`docs/wokwi/diagram.json`) utilise un Arduino Uno avec d'autres broches ; le prof l'a accepté. Le tableau ci-dessus est le câblage réel.

---

## 2. Configurer une station à partir de zéro

1. **Alimenter la station.** Sans configuration, elle ouvre le réseau Wi-Fi `station-` + les 6 derniers caractères de son ID, par exemple `station-713f58`, sans mot de passe. Les LED font un chenillard.
2. **Connecter son téléphone** à ce réseau. Le formulaire s'ouvre tout seul ; sinon, aller sur <http://192.168.4.1>. Couper les données mobiles, sinon le téléphone peut quitter le réseau.
3. **Remplir le formulaire** : nom et mot de passe du Wi-Fi, adresse du hub, port (`1883`), nom de la station, emplacement. « Afficher le mot de passe » permet de vérifier ce qu'on a tapé.
4. **« Enregistrer et redémarrer ».** La station rejoint le Wi-Fi, puis le hub, et envoie sa demande.
5. **L'équipe du hub l'accepte**, et la station commence à publier.

### Règles du formulaire

- Tous les champs sont obligatoires sauf le mot de passe Wi-Fi (vide = réseau ouvert).
- Le mot de passe doit faire de 8 à 63 caractères.
- Le port doit être un nombre entier de 1 à 65535.
- Le nom et l'emplacement font au plus 32 octets (une lettre accentuée compte pour 2).
- Chaque erreur s'affiche en rouge, et les valeurs saisies sont conservées.

### Si la configuration échoue

| Situation | Ce qui se passe |
|---|---|
| Wi-Fi non rejoint en 30 s | Le formulaire se rouvre avec la raison (« mauvais mot de passe » ou « réseau introuvable »). Les valeurs sont conservées, sauf le mot de passe : le laisser vide pour garder celui enregistré. |
| Hub jamais joint en 60 s | Le formulaire se rouvre avec « Impossible de joindre le hub à … ». |
| Aucun téléphone sur le formulaire rouvert pendant 3 min | La station redémarre et réessaie. |

---

## 3. Ce que montrent les LED

| LED | Signification |
|---|---|
| chenillard, une à la fois | mode configuration, point d'accès ouvert |
| les 6 clignotent vite (250 ms) | connexion au Wi-Fi en cours |
| les 6 clignotent lentement (1 s) | sur le Wi-Fi, recherche du hub |
| les 2 LED de plage clignotent lentement | en attente de la décision du hub |
| les 2 LED de plage fixes | acceptée, publication en cours |
| les 2 LED de plage flashent brièvement toutes les 2 s | refusée ou suspendue |
| les 6 flashent brièvement chaque seconde | échec de lecture du capteur |
| les 6 clignotent pendant 10 s | commande « identify » reçue du hub |
| les LED se remplissent une à une | bouton maintenu (avertissement de réinitialisation) |

### Plages

Calculées sur la valeur arrondie à 0,1 :

| | Bleue | Verte | Rouge |
|---|---|---|---|
| Température | moins de 15 °C | de 15 à moins de 25 °C | 25 °C et plus |
| Humidité | moins de 40 % | de 40 à moins de 60 % | 60 % et plus |

---

## 4. Le bouton

- **Appui court (moins de 1 s)** : mesure tout de suite et publie si la station est acceptée. Ne décale pas l'intervalle régulier. Deux appuis à moins de 2 s d'écart réutilisent la même lecture, car le DHT22 échoue s'il est lu plus vite.
- **Maintien 5 s** : les LED se remplissent en avertissement ; relâcher avant 5 s annule. À 5 s, la station publie `offline` (si connectée), efface toute sa mémoire et redémarre comme neuve. La commande `reset` du hub fait la même chose.

---

## 5. Protocole (spec v1.0)

- **ID** : adresse MAC Wi-Fi de la station, 12 caractères hexadécimaux en minuscules. Cette carte : `4c11ae713f58`.
- **Topics** sous `weather/stations/<id>/` :
  - envoyés : `request`, `availability`, `measurements`
  - reçus : `config`, `admission`, `command`
- **Format d'une mesure** :
  ```json
  {"temperature_c":25.2,"humidity_pct":44.0,"timestamp":"2026-12-11T14:41:32Z"}
  ```
- **Une mesure n'est jamais publiée** si la lecture a échoué, si l'heure est inconnue (NTP), si l'heure est antérieure à 2026, si une valeur est hors plage (−20 à 60 °C, 0 à 100 %), ou si la station n'est pas acceptée.
- L'heure vient d'abord du serveur NTP du hub, car `WIFI_Events` bloque le NTP d'internet.

---

## 6. Page en direct

Une fois connectée, la station sert une page à sa propre adresse (affichée sur le port série, par exemple `http://10.10.221.80`). Elle montre :

- la température et l'humidité, sur des panneaux colorés comme les LED
- une échelle avec les seuils
- l'état
- les voyants Hub / Acceptée / Hors ligne
- le nombre d'appuis sur le bouton depuis le dernier redémarrage

Elle se rafraîchit chaque seconde. `/data` renvoie les mêmes valeurs en JSON.

---

## 7. Chiffres mesurés, et comment

| Mesure | Valeur | Méthode |
|---|---|---|
| Taille du firmware | 1 079 013 octets (82 % de la flash), 52 560 octets de RAM (16 %) | sortie de `arduino-cli compile` |
| Temps de réponse de `/data` | 0,02 à 0,32 s | 5 requêtes `curl -w %{time_total}` depuis un portable sur `WIFI_Events` |
| Reprise de la publication après réactivation | 2,4 s | horodatages du journal série pendant le test avec le hub |
| Coupure de courant pendant l'enregistrement | nouvelle config complète après redémarrage | USB débranché juste après « Enregistrer » |
| Redémarrage du hub | « Hub lost », nouvel essai toutes les 5 s, reconnexion automatique | broker de test arrêté puis relancé sur le portable |
| Messages malformés | 12 envoyés, 12 ignorés avec une raison | `mosquitto_pub` vers un broker de test |

---

## 8. Bibliothèques, et pourquoi

| Bibliothèque | Pourquoi |
|---|---|
| PubSubClient 2.8 | client MQTT (imposé par la spec) |
| ArduinoJson 7.4.3 | lire les messages du hub et vérifier « tous les champs, et seulement eux » |
| DHT sensor library for ESPx 1.19 | lire le DHT22 |
| WiFi, WebServer, DNSServer, Preferences | intégrées au core ESP32 : Wi-Fi, formulaire et page en direct, portail captif, stockage en flash |

Paquet de carte : `esp32:esp32` 4.0.0, carte « ESP32 Dev Module ».

---

## 9. Organisation du dépôt

- `station/station.ino` : le firmware
- `tests/wiring_test` : allume chaque LED à tour de rôle et affiche l'état du bouton
- `tests/memory_test` : prouve que la flash survit à un redémarrage et à une coupure de courant
- `docs/` : le schéma Wokwi et le diagramme d'états

Aucun secret dans le code ni dans l'historique : les réglages Wi-Fi et hub sont saisis uniquement dans le formulaire et stockés dans la flash de l'ESP32.
