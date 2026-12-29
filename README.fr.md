# Bosch eBike Smart System – Intégration Home Assistant

[![hacs_badge](https://img.shields.io/badge/HACS-Custom-41BDF5.svg)](https://github.com/hacs/integration)
[![HA Version](https://img.shields.io/badge/Home%20Assistant-2024.1%2B-blue.svg)](https://www.home-assistant.io/)

> [Deutsch](README.md) | [English](README.md#english) | [Nederlands](README.nl.md) | **Français** | [Italiano](README.it.md) | [Español](README.es.md) | [Čeština](README.cs.md)

> **⚠️ Note de mise à jour (depuis v1.17.6) :** Le dossier de l'intégration s'appelle désormais `ha_bosch_ebike` (auparavant `bosch_ebike`). Ta configuration, tes appareils et tes réglages restent inchangés. Si **les deux** dossiers sont présents dans `config/custom_components/` après la mise à jour (via HACS ou le Marketplace), supprime une fois l'ancien `bosch_ebike` et redémarre Home Assistant.

> ### ⚠️ Exigence régionale
> Cette intégration est prévue pour un compte Bosch SingleKey ID **enregistré au sein de l'UE**. Elle utilise l'API officielle Bosch Data Act, que Bosch met à disposition pour les comptes de l'UE. Rien n'est garanti pour les autres régions : les comptes de ces régions peuvent être refusés par le point de terminaison de l'API, et l'intégration ne peut alors pas se connecter. Le retour d'expérience ci-dessous montre qu'avec un compte américain, cela peut fonctionner.
>
> **Retour d'expérience États-Unis (novembre 2026) :** avec un compte SingleKey ID enregistré aux États-Unis (Smart System), la mise en place fonctionne entièrement : enregistrer l'app dans le portail Data Act, configurer l'intégration **puis activer le partage des données (étape 5)**. Sans l'étape 5, la connexion réussit, mais Bosch renvoie **0 vélo et 0 sortie sans message d'erreur** : termine d'abord l'étape 5 et recharge l'intégration avant de supposer un blocage régional.
>
> Tant que le partage des données manque, Home Assistant affiche sous **Paramètres → Système → Réparations** le message **« Bosch n'indique aucun vélo pour … »**. Il disparaît dès que Bosch indique un vélo.

> ### 🔌 De vraies données en direct via Bluetooth (smart system v19+)
> En plus de l'intégration, ce dépôt contient aussi une **passerelle BLE ESPHome** qui transforme un ESP32 en pont vers le **Bosch eBike Live Data Interface**. Le SoC de la batterie, la vitesse, le compteur kilométrique & co. arrivent ainsi en temps réel dans Home Assistant. Il existe désormais aussi une **passerelle double**, qui relie un seul ESP32 à deux vélos Bosch en même temps.
>
> 🚀 **Flasher sans installer ESPHome** : branche un ESP32 (ou ESP32-C3, par ex. « C3 Mini ») en USB, ouvre dans Chrome / Edge **[https://xunil99.github.io/ha-bosch-ebike/](https://xunil99.github.io/ha-bosch-ebike/)** et clique sur *Install*. L'installateur détecte automatiquement la puce et flashe le firmware adapté (y compris la variante passerelle double). La configuration Wi-Fi se fait dans la même étape du navigateur. Guide complet (DE/EN) avec l'appairage via l'app Flow : [`esphome/`](https://github.com/Xunil99/ha-bosch-ebike/tree/main/esphome).
>
> **Un grand merci à PEPITO82** pour ses tests infatigables de la passerelle double : sans ces tests, la passerelle double ne fonctionnerait toujours pas aujourd'hui, et j'aurais abandonné le projet depuis longtemps.

> ### 🖥️ En option : écran 4,3" pour la date, la météo et les données en direct
> En plus de la passerelle, il existe maintenant un deuxième firmware pour le **Guition/Sunton JC4827W543** (ESP32-S3 avec écran tactile IPS 4,3"). Il lit les capteurs de la passerelle depuis Home Assistant et affiche la date, l'heure, la météo et jusqu'à deux eBikes en parallèle. Les utilisateurs existants de la passerelle n'ont rien à changer, l'écran est purement additif. Guide d'installation : [`esphome/DISPLAY.md`](https://github.com/Xunil99/ha-bosch-ebike/blob/main/esphome/DISPLAY.md).

---

## Français

### Description

Cette intégration personnalisée connecte ton **Bosch eBike Smart System** à Home Assistant. Elle lit les données du vélo (kilométrage, heures moteur, cycles de charge de la batterie) et les données d'activité (dernière sortie, vitesse, cadence, puissance) directement depuis l'API officielle Bosch Data Act.

**Seuls les eBikes équipés du Bosch Smart System sont pris en charge** (pas le système Classic Line).

### 🆕 eBike System 2 (BES2) – NOUVEAU, actuellement en test (alpha)

L'intégration prend désormais **aussi** en charge l'ancien **eBike System 2 (BES2)**, en plus du Smart System. Les utilisateurs actuels du Smart System ne sont **pas affectés** : le système se choisit **par entrée d'intégration**, ta configuration existante reste inchangée.

> **⚠️ Remarque :** La prise en charge du BES2 est **nouvelle et actuellement en test (alpha)**.

**Configuration (différence avec le Smart System) :** sur le portail Bosch Data Act ([portal.bosch-ebike.com/data-act](https://portal.bosch-ebike.com/data-act)), les propriétaires de BES2 se connectent via **« Bosch eBike Connect user? Log in here »** (l'identité eBike Connect), et **non** via SingleKey ID, puis créent une App / un Client-ID comme d'habitude. Lors de l'ajout de l'intégration dans Home Assistant, choisis **eBike System 2** à la **première étape (sélection du système)**, puis saisis le Client-ID. Pour **accorder le partage des données**, le point d'entrée habituel flow.bosch-ebike.com ne fonctionne souvent pas pour les comptes eBike Connect - utilise à la place ce lien direct, qui te connecte en tant qu'utilisateur eBike Connect et t'amène directement sur la page Data Act : [flow.bosch-ebike.com/login?returnTo=%2Fdata-act&kc_idp_hint=ebike-connect](https://flow.bosch-ebike.com/login?returnTo=%2Fdata-act&kc_idp_hint=ebike-connect). Active ensuite là-bas l'interrupteur (toggle) pour le Client créé plus haut.

**Jeu de données réduit par rapport au Smart System.** Le BES2 fournit moins de données :

- **Disponible :** les sorties (distance, durée, vitesse moy./max., cadence, puissance, dénivelé, calories, fréquence cardiaque en option via le détail de l'activité), les statistiques globales et la trace GPS sur la carte.
- **Non disponible :** compteur kilométrique, autonomie par mode d'assistance, prochaine révision, cycles de charge de la batterie / Wh sur la durée de vie / State of Health, vol/localisation et la passerelle BLE en direct.

Ces entités n'existent tout simplement pas pour les vélos BES2.

### 🆕 COBI (SmartphoneHub, bêta)

À partir de la version 1.20.0, l'intégration lit aussi **COBI**, à savoir le **SmartphoneHub avec l'app COBI.Bike**. Bosch propose pour cela une interface dédiée dans le portail Data Act, l'« Activity & Hub API (COBI) ». Smart System et eBike System 2 ne changent pas : le système se choisit pour chaque entrée de l'intégration.

**Ce que tu obtiens**

- Des capteurs pour la dernière sortie : date, début, fin, distance, durée, dénivelé positif, vitesse moyenne, vitesse maximale et jours depuis la dernière sortie
- Des totaux sur toutes les sorties : nombre, distance (additionnée à partir de tes sorties), durée, dénivelé positif et vitesse moyenne
- La distance et le nombre de sorties pour cette semaine (à partir du lundi), ce mois et cette année
- Un appareil par SmartphoneHub avec son numéro de série, son rôle (propriétaire ou invité) et sa date d'activation
- L'événement `ha_bosch_ebike_new_activity` à chaque nouvelle sortie

**Ce qui manque parce que Bosch ne le fournit pas pour COBI :** batterie, compteur kilométrique du vélo, moteur, tracé sur la carte, fréquence cardiaque, calories, cadence et puissance. Les cartes (2D, 3D, heatmap) restent vides pour COBI.

**Configuration**

1. Crée une app dans le portail Bosch Data Act comme décrit à l'étape 1 (même redirect URI et même login URL que pour le Smart System). Tu t'y connectes avec ton SingleKey ID. Si tu utilises déjà le Smart System, tu peux reprendre la même app et le même Client-ID.
2. Ajoute l'intégration dans Home Assistant et choisis **« COBI (SmartphoneHub, COBI.Bike app) »** à la première étape.
3. Saisis le Client-ID et connecte ton compte chez Bosch.

Les données sont récupérées toutes les 30 minutes. Elles ne changent qu'après que l'app COBI.Bike a transmis une sortie. Pour les récupérer tout de suite, utilise l'action `homeassistant.update_entity` sur l'un des capteurs.

Si Home Assistant affiche sous **Paramètres → Système → Réparations** le message indiquant que Bosch ne fournit aucune donnée COBI, Bosch n'a renvoyé ni hub ni sortie. Le plus souvent, le partage des données n'est pas encore actif.

**Remarques sur la bêta**

- L'étape de configuration contient une section repliée **« Advanced (for testing only) »** avec le champ **« Login route (kc_idp_hint) »**. Ne le remplis pas. Il sert uniquement à essayer une autre voie de connexion si la connexion avec SingleKey ID ne fonctionne pas.
- Le fichier de diagnostic aide pour les tests : **Paramètres → Appareils et services → Bosch eBike → ⋮ → Télécharger les diagnostics**. Pour COBI, la partie écrite par l'intégration ne contient que des noms de champs et des nombres : aucune position et aucun numéro de série. Home Assistant ajoute des informations générales comme sa version et le fuseau horaire.
- Bosch n'indique pas dans quelle unité la durée de roulage est fournie. L'intégration la détecte automatiquement. Si la durée manque, le capteur affiche le temps entre le début et la fin de la sortie (attribut `estimated`).
- Les sorties sans moteur (BIOBIKE) sont comptées. L'attribut `rides_by_bike_type` des capteurs de totaux montre la répartition.

### Fonctionnalités

- **Données du vélo :** kilométrage, heures moteur (total & avec assistance), vitesse maximale d'assistance, modes d'assistance actifs, vitesse de l'aide à la poussée, kilométrage du prochain entretien
- **Données de batterie :** Wh fournis sur la durée de vie, cycles de charge (total, sur le vélo, externe)
- **Dernière sortie :** distance, durée, vitesse moyenne/maximale, cadence (moy./max.), puissance du cycliste en watts (moy./max.), calories brûlées, dénivelé (montée/descente), titre, date
- **Statistiques globales :** nombre total de sorties, distance totale, temps de conduite total, calories totales, dénivelé total, moyennes de vitesse/puissance/cadence sur toutes les sorties
- **Export des traces GPS :** export de toutes les sorties en fichiers GPX (avec vitesse, cadence et puissance en tant que Garmin TrackPointExtension)
- **Affichage cartographique interactif :** carte Lovelace personnalisée avec traces GPS, code couleur selon la vitesse, sélecteur de date et navigation prev/next
- **Carte 3D avec chase-cam, curseur temporel et ombres des bâtiments :** carte Lovelace personnalisée (`bosch-ebike-3d-map-card`) pour la vue détaillée d'une sortie avec bâtiments en 3D, une caméra qui suit le vélo par derrière, vitesse de lecture proportionnelle (par défaut 60× le temps réel) et ombres portées selon la position du soleil à l'heure de la sortie (MapLibre + OpenFreeMap, gratuit et sans clé API)
- **Carte de tableau de bord avec photo du vélo, données en direct et pilotage de la charge :** carte Lovelace personnalisée (`bosch-ebike-dashboard-card`) avec ta propre photo du vélo, kilométrage, niveau de batterie, état de charge, capteur de puissance de charge optionnel, curseur de SoC cible ainsi que boutons Start/Stop via une prise connectée
- **Renouvellement automatique du token** via refresh token
- **Intervalle d'interrogation de 10 minutes** (toutes les sorties sont importées au premier démarrage)

### 🆕 Données en direct via Bluetooth (passerelle ESPHome)

En plus de l'intégration cloud, tu trouveras dans le sous-dossier [`esphome/`](https://github.com/Xunil99/ha-bosch-ebike/tree/main/esphome) un **composant externe ESPHome** qui transforme un ESP32 en pont vers le **Bosch eBike Live Data Interface (LDI)** (BLE, smart system v19+). Les valeurs en temps réel (vitesse, SoC de la batterie, cadence, puissance du cycliste, kilométrage, état des feux, état de verrouillage, …) arrivent ainsi dans HA sous forme de capteurs ESPHome – en complément de l'historique des sorties basé sur le cloud.

🚀 **Le chemin le plus rapide sans connaissances ESPHome** : branche l'ESP32, ouvre **https://xunil99.github.io/ha-bosch-ebike/** dans Chrome / Edge et clique sur *Install*. Le flash du firmware et la configuration Wi-Fi se déroulent entièrement dans le navigateur – aucune installation d'ESPHome nécessaire.

Guide complet : **[esphome/README.md](https://github.com/Xunil99/ha-bosch-ebike/blob/main/esphome/README.md)**

> **Projets apparentés :** Pas d'ESP32 sous la main, mais un Raspberry Pi ? [ha-bosch-ebike-pibridge](https://github.com/possm/ha-bosch-ebike-pibridge) de [@possm](https://github.com/possm) est un portage communautaire en Python (BlueZ + MQTT) qui tourne directement sur le Pi, prend en charge **deux vélos simultanément** et fournit son propre tableau de bord web.

#### Utiliser les valeurs en direct pour un calcul exact des sorties (optionnel, à partir de la v1.10.0)

Quand la passerelle fonctionne, tu peux renseigner deux capteurs dans les **options de l'intégration** (HA → *Paramètres → Appareils et services → Bosch eBike → Configurer*) :

- **Capteur de kilométrage en direct** (par ex. `sensor.ebike_odometer_live`)
- **Capteur de niveau de batterie en direct** (par ex. `sensor.ebike_battery_soc_live`)

S'ils sont définis, l'intégration interroge à chaque mise à jour de sortie le recorder de HA pour obtenir la valeur de ces capteurs au début et à la fin de la sortie. Les différences donnent :

- **Distance exacte de la sortie** (différence de kilométrage au lieu du calcul GPS du cloud).
- **Consommation exacte de batterie en Wh** ((SoC début − SoC fin) × capacité de la batterie / 100).

Ces valeurs remplacent l'ancienne estimation par instantané dans les capteurs *Last Ride Distance*, *Battery Consumption Wh*, *consommation %*, etc. Si aucun échantillon BLE n'était disponible dans la fenêtre de tolérance (±5 min) au début ou à la fin de la sortie (vélo hors de portée), l'intégration retombe de manière transparente sur l'ancienne logique cloud. Les deux champs sont optionnels et indépendants – tu peux aussi n'en définir qu'un seul.

### 🆕 Données en direct depuis l'app EBikeData

L'app iPhone [EBikeData](https://apps.apple.com/fr/app/ebikedata/id6760475380) peut envoyer à Home Assistant les valeurs en direct de ton vélo Smart System tant qu'elle est connectée au vélo en Bluetooth : niveau de batterie, énergie restante, température de la batterie, vitesse, mode d'assistance, puissance du cycliste et du moteur, cadence, compteur kilométrique, part personnelle et pente. En option (à activer dans l'app), aussi la position.

Le côté app arrive avec EBikeData 2.2. En attendant que cette version soit sur l’App Store, elle est disponible en bêta TestFlight : [rejoindre la bêta](https://testflight.apple.com/join/wn9vcGV3).

Mise en place :
1. Ouvre **Paramètres → Appareils et services → Bosch eBike → Configurer → Live data from EBikeData**.
2. Active **Receive live data from EBikeData** et enregistre.
3. Saisis l'URL du webhook affichée dans EBikeData sous **Compte → Home Assistant** : colle-la, scanne le code QR de la notification ou touche sur l'iPhone le lien « Open in EBikeData on the iPhone ». Avec Home Assistant Cloud, une URL cloud qui fonctionne aussi en déplacement est également proposée.

Les valeurs apparaissent comme capteurs « Live … » sur l'appareil du vélo, avec « Live status » (actif, connecté sans valeurs, déconnecté), « Live last update » et, dès qu'une position arrive, le traceur « Live location ». Après 10 minutes sans message ou à la déconnexion, les valeurs deviennent « indisponibles ». L'app envoie au plus toutes les 15 secondes, et en arrière-plan seulement tant qu'elle tourne déjà en Bluetooth.

**Capteurs d'historique (optionnel, expérimental) :** Sans réseau en route, les valeurs en direct de cette période sont perdues. Le deuxième interrupteur **Keep history sensors for values sent later** du même menu crée en plus des capteurs « History … » par vélo. Ils reçoivent chaque valeur en direct avec l'heure de sa mesure, et l'app livre les valeurs manquées dès que Home Assistant est de nouveau joignable (jusqu'à 7 jours en arrière, sans position). Le graphique montre alors la sortie en continu ; seules les premières secondes d'une coupure restent ouvertes. Ces capteurs sont faits pour les graphiques uniquement : les automatisations et les entrées réagiraient à d'anciennes valeurs, les capteurs « Live … » restent là pour cela. Ils doublent à peu près ce que les données en direct écrivent dans le recorder, et l'historique remonte aussi loin que ton recorder conserve les données (10 jours par défaut). Il n'y a pas de statistiques à long terme pour eux. La livraison après coup demande EBikeData 2.8.2 ou une version ultérieure ; avec les versions plus anciennes de l'app, les capteurs affichent les mêmes valeurs que les capteurs Live.

L'URL est le mot de passe : quiconque la connaît peut envoyer des valeurs, ne la partage donc pas. Uniquement pour le Smart System, pas pour l'eBike System 2 ni COBI.

### Prérequis

1. Un eBike avec **Bosch Smart System** (par ex. Performance Line CX, SX, etc.)
2. Un compte **Bosch SingleKey ID** ([singlekey-id.com](https://singlekey-id.com))
3. Un accès au **portail Bosch eBike Flow** ([portal.bosch-ebike.com](https://portal.bosch-ebike.com))

---

### Guide pas à pas

#### Prérequis

1. Un compte **Bosch SingleKey ID** – si tu n'en as pas encore, crée-en un sur [singlekey-id.com](https://singlekey-id.com)
2. Ton eBike doit être lié à l'**app Bosch eBike Flow** ([iOS](https://apps.apple.com/app/bosch-ebike-flow/id1504451498) / [Android](https://play.google.com/store/apps/details?id=com.bosch.ebike))

---

#### Étape 1 : enregistrer une app dans le portail Bosch Data Act

1. Va sur [portal.bosch-ebike.com/data-act/app](https://portal.bosch-ebike.com/data-act/app)
2. Connecte-toi avec ton **SingleKey ID**
3. Clique sur **« Créer une app »**
4. Remplis le formulaire :
   - **Nom de l'app :** par ex. `Home Assistant`
   - **Confidential client :** laisser sur **OFF**

   > **Attention, facile à confondre :** les deux champs suivants sont tous les deux des adresses `my.home-assistant.io` qui se ressemblent à première vue. **L'ordre dans le formulaire Bosch peut différer de ce tableau** - saisis chaque valeur dans le champ portant le **nom correspondant**, pas selon la position. Si tu les inverses, tu obtiendras « Invalid parameters are given » en cliquant sur « Service aktivieren », ou « Invalid parameter: redirect_uri » de la part de Bosch lors de l'autorisation dans Home Assistant.

   | Champ dans le formulaire Bosch | Valeur | À quoi ça sert |
   |---|---|---|
   | **Redirect URI** | `https://my.home-assistant.io/redirect/oauth` | Adresse de retour **après** la connexion chez Bosch (callback OAuth) - doit être exactement celle-ci, c'est la redirection officielle « My Home Assistant » grâce à laquelle Home Assistant termine la connexion automatiquement. |
   | **Login URL** | `https://my.home-assistant.io/redirect/config_flow_start/?domain=ha_bosch_ebike` | Lien qu'ouvre **« Service aktivieren »** dans l'eBike Manager pour **démarrer** le flux de configuration directement dans ton instance Home Assistant. |

   > **Remarque :** L'intégration « My Home Assistant » doit être activée dans HA (c'est le cas par défaut). Si tu l'as désactivée, saisis plutôt `https://<ton-URL-HA>/auth/external/callback` pour **Redirect URI**.

5. Après la création, tu reçois un **Client-ID** (au format `euda-xxxxxxxx-...`).

#### Étape 2 : conserver le Client-ID

Copie le **Client-ID** – tu en auras besoin juste après.

#### Étape 3 : installer l'intégration dans Home Assistant

Installe l'intégration via le **Marketplace** (à partir de Home Assistant 2026.11, remplace HACS) ou via **HACS** (jusqu'à 2026.10), voir la section plus bas, et redémarre Home Assistant. Ce n'est qu'ensuite que le lien d'autorisation de l'eBike Manager pourra ouvrir le flux de configuration.

#### Étape 4 : configurer l'intégration (via « Service aktivieren »)

1. Ouvre **Mon eBike → eBike Manager** et la section **Data Act** (accessible via **[flow.bosch-ebike.com](https://flow.bosch-ebike.com)**).
2. Sur l'entrée de l'app créée à l'étape 1, clique sur **« Service aktivieren »**. Ton instance Home Assistant s'ouvre alors automatiquement (via la Login URL enregistrée à l'étape 1).
3. Dans Home Assistant, le flux de configuration s'ouvre : **colle le Client-ID**, **Autoriser**, connecte-toi chez Bosch et confirme.
4. L'intégration est maintenant configurée - **mais les entités manquent encore**. C'est normal, passe à l'étape 5.

> **Remarque :** Tu peux aussi ajouter l'intégration manuellement (**Paramètres → Appareils et services → Ajouter une intégration → « Bosch eBike »**, colle le Client-ID, Autoriser). Plus de localhost ni de copier-coller : Home Assistant gère le retour de connexion via la redirection « My Home Assistant », et les tokens d'accès et de rafraîchissement sont ensuite renouvelés automatiquement.

#### Étape 5 : activer le partage de données par vélo

Sans partage activé, l'API répond **403 Forbidden** et aucune entité n'apparaît.

1. Retourne dans **Mon eBike → eBike Manager → Data Act**.
2. Active l'**interrupteur (toggle)** pour le client créé à l'étape 1 - le partage s'applique **par vélo**. Lorsque le partage est actif, l'affichage passe à **« Service deaktivieren »**.
3. Dans Home Assistant, recharge l'intégration **Bosch eBike** (**⋮ → Recharger**). Toutes les **entités** apparaissent ensuite.

> **eBike System 2 (BES2) :** avec un compte eBike Connect, le chemin « Mon eBike → eBike Manager » ne mène souvent pas à la page Data Act. Utilise à la place ce lien direct : [flow.bosch-ebike.com/login?returnTo=%2Fdata-act&kc_idp_hint=ebike-connect](https://flow.bosch-ebike.com/login?returnTo=%2Fdata-act&kc_idp_hint=ebike-connect). Active là-bas l'interrupteur pour le client de l'étape 1. Sans partage, Bosch ne répond généralement pas par un 403 pour BES2, mais par une liste de vélos vide ; Home Assistant affiche alors sous **Paramètres → Système → Réparations** le message **« Bosch n'indique aucun vélo pour … »**.

> **Plusieurs apps enregistrées :** chaque app (Client-ID) enregistrée sur le portail Data Act a son propre interrupteur. Si tu utilises, en plus de Home Assistant, une deuxième app avec son propre Client-ID, active le partage pour chacune des deux. Si une app fonctionne et pas Home Assistant, il manque le plus souvent seulement l'interrupteur du client de Home Assistant.

> Si tu obtiens encore un 403 juste après l'activation ou si des entités manquent : attends quelques minutes (l'autorisation se propage côté serveur) et recharge de nouveau.

#### Étape 6 : configurer la vue cartographique (optionnel)

L'intégration contient une carte Lovelace interactive pour afficher tes traces GPS.

**Étape A : enregistrer la ressource**

> **Remarque :** À partir de la version 1.16.27, cette ressource s'enregistre **automatiquement** dès que Home Assistant a complètement démarré – en toute sécurité, sans modifier d'autres ressources existantes (la variante défectueuse et sujette aux pertes de données des versions précédentes a été remplacée). **En règle générale, tu n'as donc rien à faire ici.** Seulement si la carte apparaît malgré tout comme « Custom element doesn't exist » (par ex. parce que tu gères les ressources en mode YAML), ajoute-la une seule fois manuellement comme suit.

1. Va dans **Paramètres → Tableaux de bord**
2. Clique en haut à droite sur le **menu ⋮ à trois points** → **Ressources**
3. Clique sur **+ Ajouter une ressource** (en bas à droite)
4. Saisis les données suivantes :
   - **URL :** `/ha_bosch_ebike/bosch-ebike-map-card.js`
   - **Type de ressource :** module JavaScript
5. Clique sur **Créer**

**Étape B : ajouter la carte au tableau de bord**

1. Ouvre le tableau de bord souhaité
2. Clique en haut à droite sur le **crayon ✏️** (mode édition)
3. Clique sur **+ Ajouter une carte**
4. Fais défiler tout en bas et choisis **Manuel** (saisie YAML)
5. Colle le code suivant :
   ```yaml
   type: custom:bosch-ebike-map-card
   height: 400
   ```
6. Clique sur **Enregistrer**

> **Astuce :** Tu peux ajuster la hauteur (height) (200–1000 pixels). Recommandation : 400 pour les smartphones, 500 pour les ordinateurs.

**La carte affiche :**
- Trace GPS avec code couleur selon la vitesse (bleu → vert → jaune → rouge)
- Marqueur de départ (vert) et marqueur d'arrivée (rouge)
- Informations sur la sortie (distance, durée, vitesse moy./max., dénivelé, calories)
- Boutons **◀ Prev / Next ▶** et **sélecteur de date** pour parcourir toutes les sorties
- Le **bouton chase-cam ▶** ouvre la sortie actuellement visible dans un overlay plein écran avec la lecture complète de la carte 3D (2D / 3D / satellite, curseur, bascule nord-fixe, plein écran). Fermeture via le bouton X ou Échap.

> **Remarque :** Si la carte ne s'affiche pas correctement après une mise à jour, vide le cache du navigateur avec `Ctrl+Shift+R` (hard reload).

> **Mise à jour des cartes (HACS ou Marketplace) :** Les quatre cartes Lovelace (Map, Heatmap, Calendar, Dashboard) sont regroupées dans un seul fichier JS (`bosch-ebike-map-card.js`) et sont mises à jour automatiquement avec l'intégration. Après une mise à jour de version via HACS ou le Marketplace, effectue un hard reload du cache du navigateur, sinon le sélecteur de cartes peut ne pas encore afficher une nouvelle carte.

#### Installation via le Marketplace ou HACS (alternative)

**Manuellement dans le Marketplace** (à partir de Home Assistant 2026.11, remplace HACS) :

1. Ouvre **Paramètres → Marketplace**. À la première ouverture, tu dois accepter l'avertissement.
2. Clique en haut à droite sur **Ajouter grâce à un lien**
3. Saisis `https://github.com/Xunil99/ha-bosch-ebike` dans **Lien GitHub** et clique sur **Ajouter**. Cela nécessite une connexion à GitHub, le Marketplace te la demande.
4. Si le **Type** n'est pas reconnu, choisis **Intégration** et clique de nouveau sur **Ajouter**
5. Ouvre le dépôt dans le Marketplace, clique sur **Installer** et redémarre Home Assistant

Si tu avais installé l'intégration avec HACS : au premier démarrage avec Home Assistant 2026.11, le Marketplace reprend automatiquement ton contenu HACS, mises à jour comprises, et HACS est supprimé.

**Manuellement avec HACS** (Home Assistant jusqu'à 2026.10) :

1. Ouvre HACS dans Home Assistant
2. Clique sur **« Dépôts personnalisés »** (trois points en haut à droite)
3. Ajoute l'URL du dépôt : `https://github.com/Xunil99/ha-bosch-ebike`
4. Catégorie : **Intégration**
5. Installe l'intégration et redémarre Home Assistant

---

### Plusieurs vélos ou comptes

L'intégration prend en charge aussi bien plusieurs comptes que plusieurs vélos par compte.

**Plusieurs comptes Bosch** (par ex. un vélo par membre de la famille avec son propre SingleKey ID) :
1. Crée pour chaque compte une inscription d'app distincte avec son propre Client-ID dans le portail Bosch Data Act
2. Ajoute l'intégration plusieurs fois (**Paramètres → Appareils et services → + Ajouter une intégration → Bosch eBike**) en saisissant à chaque fois l'autre Client-ID
3. Chaque instance a ses propres capteurs et ses propres sorties

**Un vélo, plusieurs comptes** (via « Partager l'eBike » dans l'app Flow, par ex. un vélo familial) : Bosch indique le même vélo sous chaque compte, mais les sorties appartiennent au compte dont le smartphone était connecté pendant la sortie. Configure chaque compte comme sous **Plusieurs comptes Bosch**. L'instance configurée en premier conserve ses capteurs et leur historique sans changement. Chaque instance supplémentaire reçoit pour ce vélo son propre appareil avec le nom de l'instance dans le titre (par ex. « Cargo Line (Sam) ») et ses propres capteurs, de sorte que les sorties des deux comptes apparaissent côte à côte. Les instances supplémentaires s'appellent d'abord « Bosch eBike 2 », « Bosch eBike 3 », etc. ; renomme l'instance dans Home Assistant (**Paramètres → Appareils et services → Bosch eBike → ⋮ → Renommer**) et son nom apparaît dans le titre de l'appareil.

**Plusieurs vélos sous un même compte** (par ex. deux vélos avec le même SingleKey ID) :
- L'intégration crée automatiquement des capteurs distincts par vélo (drive unit, batterie, service, etc.).
- Les sorties sont attribuées au vélo dont Bosch fournit le `bikeId` avec la sortie. S'il manque ou n'appartient à aucun vélo du compte, une heuristique prend le relais (comparaison de la valeur `odometer` propre au vélo avec `startOdometer + distance` de la sortie concernée).

**Intégrer les vélos séparément** (Smart System, alternative à l'attribution automatique) : Bosch partage les données par vélo et par app (étape 5 de l'installation). Si tu crées pour le même compte deux inscriptions d'app, chacune avec son propre Client-ID, et que tu ne partages dans l'eBike Manager chaque vélo qu'avec l'une des deux apps, Home Assistant obtient deux instances d'un vélo chacune. Chaque sortie appartient alors clairement à son vélo et il n'y a plus rien à attribuer. Procède comme pour **Plusieurs comptes Bosch**, mais connecte-toi avec le même compte Bosch pour les deux instances. Astuce de [@JulianHock](https://github.com/JulianHock).

**Filtre dans la carte :** Dès qu'il y a plus d'un compte et/ou plus d'un vélo, la carte Lovelace affiche automatiquement deux champs de sélection au-dessus de la liste :
- **Compte** (visible uniquement avec plusieurs comptes)
- **Vélo** (visible uniquement avec plusieurs vélos)

La sélection filtre les sorties affichées en direct ; le tri fonctionne comme d'habitude au sein du résultat filtré.

Avec **"Tous les vélos"** et plus d'un vélo, le titre de la sortie est aussi précédé du nom de ce vélo (p. ex. "Trekking Rad — Bike Fahrt"), car Bosch ne fournit souvent qu'un titre générique, ce qui empêcherait sinon de savoir à quel vélo appartient une sortie en parcourant l'historique.

#### Verrouiller une carte sur un compte ou un vélo

Si une carte doit afficher en permanence exactement un compte ou un vélo (par ex. pour mettre deux cartes côte à côte pour des comparaisons), renseigne `account_id` et/ou `bike_id` dans la configuration de la carte. Le menu déroulant choisi est alors masqué et le filtre est verrouillé.

Tu peux choisir facilement les ID dans l'éditeur (en haut à droite dans l'édition de la carte) via des menus déroulants – pas besoin de les chercher manuellement. En option, `title` peut remplacer l'en-tête de la carte :

```yaml
type: horizontal-stack
cards:
  - type: custom:bosch-ebike-map-card
    height: 400
    title: "Mon vélo"
    account_id: <config_entry_id_compte_a>
  - type: custom:bosch-ebike-map-card
    height: 400
    title: "Vélo du partenaire"
    account_id: <config_entry_id_compte_b>
```

Les deux cartes affichent alors toujours les sorties du compte verrouillé respectif et permettent, grâce à la sélection de date/tri, de parcourir l'historique des sorties indépendamment l'une de l'autre – idéal pour comparer directement, par exemple, deux sorties effectuées le même jour. Les mêmes options fonctionnent aussi dans la `bosch-ebike-heatmap-card`.

### POI le long de l'itinéraire

Sur la carte, il y a une bascule 📍 dans les commandes. Quand elle est activée, une requête Overpass API est lancée en arrière-plan pour trouver les points suivants le long de l'itinéraire (à max. ~500 m du chemin parcouru) :

- 🔌 **Stations de recharge** (`amenity=charging_station`)
- 🛠️ **Magasins de vélos** et stations de réparation (`shop=bicycle`, `amenity=bicycle_repair_station`)
- 💧 **Eau potable** (`amenity=drinking_water`)
- 🚻 **Toilettes** (`amenity=toilets`)
- 🍽️ **Restauration** (restaurants, cafés, brasseries en plein air, restauration rapide — `amenity=restaurant/cafe/biergarten/fast_food`)

Clic sur un marqueur → popup avec nom, horaires d'ouverture/adresse/site web (si renseignés dans OSM) et lien vers OpenStreetMap. Jusqu'à 100 marqueurs sont affichés par sortie ; les résultats sont mis en cache dans le localStorage du navigateur.

### Rappels d'entretien

#### Définir soi-même l'échéance d'entretien

Pour chaque vélo, il existe deux entités modifiables :

- **`date.<bike>_service_due_date`** – date à laquelle le prochain entretien est dû
- **`number.<bike>_service_due_odometer`** – kilométrage auquel le prochain entretien est dû

Tant que tu ne saisis rien, les deux affichent la valeur de l'API Bosch (si elle y est renseignée), sinon rien. Les modifications des entités écrasent les valeurs Bosch et sont utilisées pour les rappels d'entretien.

Pour revenir en arrière, chaque vélo dispose d'un bouton **`button.<bike>_reset_service_due`** ("Reset Service Due") : il supprime les deux valeurs manuelles, après quoi la valeur Bosch s'applique de nouveau (ou rien, si Bosch n'en fournit aucune). Pour le kilométrage, saisir `0` suffit également. Ce bouton est nécessaire car le sélecteur de date de Home Assistant ne permet pas de valeur vide.

#### Tâches d'entretien personnalisées

En plus de l'échéance d'entretien fournie par Bosch (`Next Service Date`/`Next Service Odometer`), tu peux créer autant de tâches d'entretien personnalisées que tu veux – par ex. changement de chaîne tous les 3000 km, inspection tous les 365 jours. Pour chaque vélo, un capteur `Maintenance Items Due` est créé ; sa valeur est le nombre de tâches bientôt dues ou en retard, l'attribut `items` liste tous les détails (kilomètres restants, jours restants).

**Créer une tâche :** **Outils de développement → Services**, appeler le service `bosch_ebike.add_maintenance` avec :
- `bike_id` (depuis l'attribut du capteur)
- `name` (par ex. « Changement de chaîne »)
- `interval_km` et/ou `interval_days`

**Marquer une tâche comme terminée :** service `bosch_ebike.complete_maintenance` avec `bike_id` et `item_id` (depuis l'attribut du capteur). Réinitialise la date et le kilométrage à maintenant.

**Supprimer une tâche :** service `bosch_ebike.remove_maintenance`.

**Événements pour les automatisations :** Lorsque le seuil est atteint (par défaut : 30 jours / 200 km avant l'échéance), des événements HA sont déclenchés :
- `ha_bosch_ebike_service_due_soon` / `ha_bosch_ebike_service_overdue` (pour l'entretien Bosch)
- `ha_bosch_ebike_maintenance_due_soon` / `ha_bosch_ebike_maintenance_overdue` (pour les tâches personnalisées)

Tu peux ainsi construire par exemple une notification push ou un rappel lumineux.

**Événement de nouvelle sortie (à partir de la v1.19.36) :** dès qu'une sortie terminée apparaît pour la première fois lors d'une interrogation, l'événement `ha_bosch_ebike_new_activity` est déclenché – exactement une fois par sortie. Les sorties qui existaient déjà au moment de la configuration de l'intégration ne le déclenchent volontairement **pas**, afin qu'une nouvelle automatisation ne soit pas noyée sous des centaines de sorties historiques.

Les données transmises sont à plat et déjà dans les unités utilisées par les capteurs – un template n'a donc aucun calcul à faire :

| Champ | Unité | Contenu |
|---|---|---|
| `bike_id` | - | Le vélo auquel la sortie a été attribuée (peut être `null` sur les comptes avec plusieurs vélos) |
| `activity_id`, `title`, `start_time` | - | Identifiant, nom et heure de départ de la sortie |
| `distance_km` | km | Distance |
| `duration_min` | min | Durée de conduite (sans les arrêts) |
| `average_speed`, `max_speed` | km/h | Vitesse moyenne et vitesse maximale |
| `elevation_gain` | m | Dénivelé positif |
| `calories` | kcal | Calories brûlées |
| `has_tricks` | - | `true` lorsque Bosch fournit des données Trick Check pour la sortie |
| `tricks` | - | Les valeurs détaillées du Trick Check, sinon `null` |

Chaque champ peut valoir `null` si Bosch ne le fournit pas pour cette sortie. À noter : Bosch ne publie une sortie qu'une fois que l'app l'a transmise – l'événement arrive donc quand la sortie atteint le cloud, pas au moment où tu arrêtes de pédaler.

### Estimation de l'autonomie

Pour chaque vélo, deux capteurs **estiment** l'autonomie — sur la base de
ta consommation réelle (moyenne pondérée par la distance sur les derniers
~500 km d'historique de sorties) :

- **`Estimated Range (Full Battery)`** — autonomie estimée avec une batterie
  pleine (capacité de la batterie ÷ consommation moyenne en Wh/km).
  Uniquement à partir des données cloud, toujours disponible.
- **`Estimated Range (Current)`** — autonomie restante estimée
  (niveau de batterie actuel × capacité ÷ consommation moyenne). N'apparaît
  que si le **capteur de niveau de batterie en direct** de la passerelle
  ESPHome est lié dans les options de l'intégration ; se met à jour
  immédiatement lors des changements de SoC.

> ⚠️ **C'est une estimation, pas une garantie.** L'autonomie réelle dépend
> fortement du mode d'assistance, de la topographie, du vent, de la
> température et de l'état de la batterie. La base de calcul est consultable
> dans les attributs du capteur (`wh_per_km`, `tours_used`, `window_km`).
> Tant que moins de 3 sorties ou 30 km de données de consommation sont
> disponibles, les capteurs restent vides.

Les sorties dont l'énergie enregistrée est anormalement basse (moins de 2,5 Wh/km, ou 0 Wh, le plus souvent parce qu'elle n'a été saisie que partiellement) sont ignorées dans l'estimation, car elles feraient paraître l'autonomie trop élevée. Les attributs `tours_ignored` et `tours_ignored_sample` indiquent combien et lesquelles, chacune avec la source de son énergie (`cloud` = le compteur d'énergie du cloud Bosch, `ble_live` = le niveau de batterie en direct de la passerelle) ; `tours_used_by_source` compte les sorties utilisées par source, `wh_per_km_min` et `wh_per_km_max` montrent leur écart. Les sorties de moins de 5 km ne sont pas utilisées non plus : une courte sortie dit peu de chose sur l'autonomie d'une longue et se mesure le moins précisément. `tours_too_short` les compte. Si presque toutes les sorties sont écartées, les capteurs restent vides jusqu'à ce qu'il y ait assez de sorties utilisables. L'autonomie officielle de Bosch par mode, et en une seule valeur (le capteur `Range Band`, par exemple « 37–80 km »), n'est pas concernée.

### Bilan de la session de charge

Le cloud Bosch ne connaît tout simplement pas la notion de charge – il ne fournit que le niveau de batterie au moment de la dernière synchronisation. Mais quiconque fait tourner la [passerelle ESPHome LDI](https://github.com/Xunil99/ha-bosch-ebike/tree/main/esphome) dispose d'un **niveau de batterie en direct**, et cela suffit à reconstituer toute la charge.

Dès qu'un capteur de niveau de batterie en direct est renseigné pour un vélo dans les options, celui-ci reçoit un capteur **`Last Charge Energy`** (Wh). Sa valeur est l'énergie apportée par la dernière charge terminée, calculée à partir de la hausse du niveau de batterie et de la capacité de batterie configurée. Disponible en attributs :

| Attribut | Contenu |
|---|---|
| `start_soc`, `end_soc`, `soc_delta` | Niveau de batterie au début et à la fin, et la différence (%) |
| `energy_wh` | Énergie apportée, en Wh (`null` si aucune capacité n'est connue) |
| `duration_min` | Durée de la charge en minutes |
| `started_at`, `ended_at` | Début et fin sous forme d'horodatages ISO 8601 |
| `signal_gaps` | Nombre de fois où le capteur en direct a décroché pendant la charge |
| `in_progress` | `true` tant qu'une charge est en cours |

**Pourquoi cela résiste aux coupures :** une passerelle BLE perd le vélo de temps en temps – c'est le cas normal, pas l'exception (voir issue #68). Une coupure ne met donc **jamais** fin à une charge ; elle est seulement comptabilisée dans `signal_gaps`. Sinon, chaque brève sortie de portée radio serait signalée comme une charge de 20 % terminée.

Une charge est considérée comme terminée lorsque le niveau de batterie soit baisse d'au moins 1 % (le vélo roule de nouveau), soit cesse de monter pendant 30 minutes (charge finie ou chargeur débranché). Ce qui est retenu est toujours la valeur **maximale**, pas la dernière mesure : une batterie qui atteint 100 % puis retombe à 99 % par autodécharge a bien été chargée à 100 %. Les charges de moins de 3 % ne sont pas publiées du tout – ainsi, une petite recharge d'appoint dans le couloir n'écrase pas la vraie charge de la nuit précédente.

Le capteur survit à un redémarrage de Home Assistant : la dernière charge terminée est restaurée. Une charge *en cours* au moment du redémarrage n'est volontairement pas reconstituée. Fonctionne aussi avec l'eBike System 2, puisque seul le signal en direct est utilisé.

#### Dans le tableau de bord Énergie

Un deuxième capteur, **`Total Charged Energy`**, est un compteur croissant en continu sur l'ensemble des charges terminées. Ajoute-le sous **Paramètres → Tableaux de bord → Énergie → Appareils individuels** : l'eBike apparaît ensuite avec son propre coût à côté de la consommation du foyer.

> ⚠️ **C'est l'énergie qui entre dans la batterie, pas celle tirée de la prise.** Elle est calculée à partir de la hausse du niveau de batterie et de la capacité de batterie configurée. Un chargeur perd environ 10 à 15 %, l'électricité réellement facturée est donc plus élevée. Si tu as une prise connectée avec mesure de consommation sur le chargeur, inscris **celle-ci** dans le tableau de bord Énergie plutôt que ce capteur, car elle mesure justement ce qui t'est facturé.

Note que le capteur `Wh Lifetime` existant ne convient pas ici, même si Home Assistant le propose : il comptabilise l'énergie **fournie** par la batterie, c'est-à-dire les sorties, pas la charge.

### Carte planificateur d'itinéraires (BRouter)

La carte `bosch-ebike-routeplanner-card` planifie des itinéraires à vélo
directement dans le dashboard — sur la base du routeur open source
[BRouter](https://brouter.de) :

```yaml
type: custom:bosch-ebike-routeplanner-card
height: 480
```

- **Points de passage par clic** sur la carte (départ, arrivée, autant de
  points intermédiaires que tu veux ; glisser un marqueur = déplacer,
  cliquer dessus = supprimer)
- **Profils :** Trekking, Vélo de route, MTB, Le plus court
- **POI le long de l'itinéraire** (bouton 📍) : bornes de recharge, magasins
  de vélos/ateliers, eau potable, toilettes et **restauration** (restaurants,
  cafés, biergartens) — données d'OpenStreetMap/Overpass
- **Résultat :** distance, dénivelé positif/négatif, temps de trajet,
  **consommation estimée** (ta consommation moyenne issue de l'estimation
  de l'autonomie × distance)
- **Contrôle de batterie :** indicateur en feu tricolore montrant si
  l'itinéraire est faisable avec le niveau de batterie actuel (nécessite le
  capteur de niveau de batterie en direct lié) — comme les capteurs
  d'autonomie, une **estimation**, pas une garantie
- **Profil d'altitude** sous forme de diagramme sous la carte
- **Export GPX** de l'itinéraire planifié (importable dans Garmin Connect,
  Komoot, l'app Flow, etc.)
- **Enregistrer & charger des itinéraires :** sauvegarder les itinéraires
  planifiés sous le nom de ton choix (stockés dans Home Assistant,
  disponibles sur tous tes appareils), les recharger via la liste 📁,
  continuer à les modifier ou les supprimer

Options : `title`, `height`, `brouter_url` (ta propre instance BRouter au
lieu de brouter.de), `entity` (capteur d'autonomie), `soc_entity` (niveau
de batterie en direct).

> **Confidentialité :** Les coordonnées des points de passage sont envoyées
> au serveur BRouter configuré pour le calcul de l'itinéraire — par défaut le
> serveur public `brouter.de`, financé par des dons. Si tu préfères éviter
> cela, héberge BRouter toi-même (Docker) et saisis l'URL sous `brouter_url`.

### Carte heatmap – toutes les sorties sur une seule carte

Une deuxième variante de carte, `bosch-ebike-heatmap-card`, superpose toutes les sorties d'une sélection sous forme de lignes semi-transparentes. Menus déroulants de filtre pour la période (30 jours / 3 mois / 12 mois / tout), le compte et le vélo. En dessous, une ligne d'état avec le nombre de sorties et de kilomètres de la sélection. Le style de fond de carte et l'apparence du tracé sont configurables, avec par défaut un bleu vif qui se détache bien des routes rouges/oranges du fond OSM.

```yaml
type: custom:bosch-ebike-heatmap-card
height: 600
map_style: topo        # osm (par défaut) / topo / sat
track_color: "#0050ff" # valeur par défaut, indiquée ici à titre d'exemple
track_opacity: 0.5     # 0-1
track_weight: 3        # épaisseur du trait en px
```

Les quatre options sont facultatives, sans indication les valeurs par défaut ci-dessus s'appliquent.

Le premier affichage peut prendre un peu de temps – pour chaque sortie pas encore récupérée, un appel API supplémentaire est effectué (avec limite de concurrence). Les traces sont mises en cache en mémoire côté serveur, les appels suivants sont immédiats.

### Carte calendrier – heatmap des jours de sortie façon GitHub

La carte `bosch-ebike-calendar-card` affiche une heatmap annuelle dans le style de l'aperçu des contributions GitHub : 7 lignes pour les jours de la semaine, une colonne par semaine calendaire, chaque cellule colorée selon les kilomètres parcourus ce jour-là. Au survol, une infobulle apparaît avec la date, le nombre de sorties et la distance. La ligne de statistiques en dessous affiche les jours actifs, les sorties et la distance totale sur la période choisie.

```yaml
type: custom:bosch-ebike-calendar-card
```

Menus déroulants de filtre en haut pour la période (12 mois / 24 mois / 5 ans / tout), le compte et le vélo. Un filtre fixe de compte ou de vélo peut être verrouillé via YAML (mêmes options que pour les cartes map et heatmap) :

```yaml
type: custom:bosch-ebike-calendar-card
title: L'année vélo de Volker
account_id: 01HXYZ...
bike_id: bike-uuid-1
```

Paliers de couleur par jour : vide, 1-10 km, 10-25 km, 25-50 km, 50+ km. Les couleurs proviennent des variables de thème HA ; les thèmes clairs ressemblent à GitHub-light, en mode sombre la palette sombre correspondante est chargée automatiquement.

> **Projets apparentés :** Encore plus de statistiques ? [ebike-cards](https://github.com/JulianHock/ebike-cards) de [@JulianHock](https://github.com/JulianHock) complète ces cartes avec des statistiques de sorties par semaine, mois ou année (y compris durée et calories), la comparaison de plusieurs vélos, les tricks par vélo, la dernière sortie, les records et un objectif annuel. Les cartes n'ont besoin que de cette intégration, s'installent via le Marketplace ou HACS comme dépôt personnalisé (catégorie Dashboard) et sont pour l'instant libellées en allemand. [Ouvrir dans le Marketplace ou HACS](https://my.home-assistant.io/redirect/hacs_repository/?owner=JulianHock&repository=ebike-cards&category=plugin)

### Carte 3D – suivi chase-cam avec curseur temporel et position du soleil

La carte `bosch-ebike-3d-map-card` est une carte parallèle à la carte 2D classique. Elle démarre avec une liste des dernières sorties. Au clic sur une sortie, la vue détaillée 3D s'ouvre avec MapLibre et les tuiles vectorielles gratuites d'OpenFreeMap : la **caméra suit le vélo en perspective à la troisième personne** (« chase-cam »), le bearing tourne en fonction de la direction de conduite, le pitch et le zoom sont configurables. Lorsqu'on déplace le curseur, la caméra pivote en même temps. L'éclairage de la carte s'adapte à la position du soleil à l'heure de la sortie.

```yaml
type: custom:bosch-ebike-3d-map-card
title: Sortie en 3D
height: 540
default_pitch: 55      # inclinaison de la chase-cam
chase_zoom: 17         # env. 100 m de visibilité vers l'avant
playback_speed: 60     # 60x temps réel (sortie d'1 h = 1 min de lecture)
```

**Ce que la carte affiche :**

- Liste des sorties (vue par défaut) avec date, titre, distance et durée
- Chase-cam 3D après un clic sur une sortie, avec extrusions de bâtiments issues d'OpenStreetMap
- Polyligne de la trace en deux couches (glow + ligne principale) pour une bonne lisibilité
- Marqueurs de départ et d'arrivée ainsi qu'un marqueur de position bleu pulsant qui représente le vélo
- Curseur temporel avec les heures de début/fin de la sortie, scrubbable ; la caméra pivote de manière synchrone
- Bouton lecture/pause pour la lecture en accéléré (durée configurable)
- Statistiques en direct à la position du curseur : distance cumulée, vitesse, altitude
- Le chip heure et soleil dans l'overlay affiche l'heure actuelle et la phase de lumière du jour (nuit, crépuscule, heure dorée, plein jour)
- **Ombres portées des bâtiments** au sol, projetées à partir de l'azimut et de la hauteur du soleil à l'heure du curseur. Les ombres sont affichées en plein jour, plus longues quand le soleil est bas (limitées à 400 m), masquées la nuit. Mise à jour automatique quand la caméra pivote vers une nouvelle zone urbaine ou que le curseur est déplacé.
- **Export vidéo** à droite du curseur : le bouton d'enregistrement lance une lecture depuis le début de la sortie et enregistre en parallèle le contenu de la carte sous forme de vidéo. À la fin de la sortie, un téléchargement de fichier démarre automatiquement (env. 20-40 Mo par minute). Le format est déterminé par le navigateur : **MP4** dans un Chrome moderne (≥ 126) et Safari (≥ 14.4), sinon **WebM**. Entièrement dans le navigateur via `canvas.captureStream()` + `MediaRecorder`, le serveur HA n'intervient pas du tout.
- Le bouton retour ramène à la liste des sorties

**Options de configuration de la carte :**

| Option | Défaut | Description |
|---|---|---|
| `title` | "Bosch eBike 3D-Touren" | Texte de l'en-tête |
| `height` | 540 | Hauteur de la carte en pixels |
| `default_pitch` | 55 | Inclinaison de la chase-cam (20-65°). 20 ≈ vue aérienne, 65 ≈ first-person |
| `chase_zoom` | 17 | Zoom de la chase-cam (14-19). Plus haut = plus proche, 17 ≈ 100 m de visibilité vers l'avant |
| `chase_lookahead` | 30 | Distance de look-ahead en mètres. À quelle distance devant le vélo se trouve la cible de la caméra. Plus petit = vélo plus haut dans l'image. 0 = caméra centrée directement sur le vélo. |
| `smooth_window` | 15 | Fenêtre de lissage du bearing. Plus haut = caméra plus fluide, mais coupe les virages plus largement. 5 paraît tremblotant, 40 très lent |
| `track_smooth_window` | 2 | Lissage de la position de la trace pour le chemin de la caméra. 0 = désactivé (GPS brut, peut trembler), 2 = doux (défaut), 5+ coupe éventuellement visiblement les virages. La ligne de trace affichée montre quoi qu'il arrive toujours le GPS brut |
| `playback_speed` | 60 | Multiplicateur de temps réel pour le bouton lecture. 60 = 60× plus rapide que la vraie sortie, une sortie d'1 h se lit en 1 min, une sortie de 30 min en 30 s |
| `animate_seconds` | — | Optionnel. Force une durée de lecture fixe (par ex. toujours 25 s), remplace `playback_speed` |
| `show_date` | 1 | Afficher le chip de date dans l'overlay (0 = désactivé) |
| `show_time` | 1 | Afficher le chip d'heure dans l'overlay (0 = désactivé) |
| `show_sun` | 1 | Afficher le chip de position du soleil dans l'overlay (0 = désactivé) |
| `show_speed` | 1 | Afficher la vitesse dans la barre de stats en bas (0 = désactivé) |
| `show_distance` | 1 | Afficher la distance cumulée dans la barre de stats (0 = désactivé) |
| `show_elevation` | 1 | Afficher l'altitude (0 = désactivé) |
| `stats_as_chips` | 0 | 1 = distance, vitesse et altitude sous forme de chips d'overlay en haut à gauche au lieu de la barre de stats en bas. 0 = ligne de stats classique dans la barre de commandes (défaut) |
| `account_id` | (vide) | Verrouiller sur un compte, comme pour la carte 2D |
| `bike_id` | (vide) | Verrouiller sur un vélo |

Remarque : les éléments d'overlay masqués sont automatiquement absents aussi de la vidéo téléchargée, puisque l'enregistrement capture simplement le contenu affiché de la carte.

**Dépendances et remarques :**

- MapLibre GL est chargé depuis unpkg.com au premier appel (env. 800 Ko gzippé, ensuite mis en cache)
- OpenFreeMap fournit les tuiles vectorielles sans clé API et sans inscription
- La carte n'est chargée que lorsque l'utilisateur l'ouvre réellement. Les cartes existantes (Map, Heatmap, Calendar, Dashboard) ne sont pas affectées.
- Le rendu 3D est fluide sur ordinateur et sur les appareils mobiles modernes. Avec des traces très longues (> 10 000 points), des saccades peuvent apparaître sur des appareils plus anciens.
- La couverture des bâtiments OSM est dense en ville, plus clairsemée à la campagne. Les sorties en zone urbaine en profitent le plus.
- **Les ombres du terrain** (montagnes, collines) ne sont volontairement pas incluses. Elles nécessiteraient une source de tuiles DEM (Maptiler avec clé API, AWS Open Data SRTM ou données d'altitude auto-hébergées) plus un ray-casting maison dans le shader. Si l'intérêt est là, cela pourra être ajouté dans une version ultérieure.

### Carte de tableau de bord – photo du vélo, données en direct et pilotage de la charge

La carte `bosch-ebike-dashboard-card` est conçue comme un affichage combiné pour le tableau de bord du salon : en haut une photo personnelle du vélo, en dessous les valeurs en direct de la passerelle ESPHome et, en option, les éléments de commande d'une prise connectée à laquelle est branché le chargeur. Tous les champs sont optionnels – ce qui n'est pas configuré est masqué proprement par la carte au lieu d'afficher une ligne vide.

```yaml
type: custom:bosch-ebike-dashboard-card
title: Performance CX
bike_image: /local/ebike-cx.jpg
odometer_entity: sensor.ebike_odometer_live
battery_entity: sensor.ebike_battery_soc_live
charging_entity: binary_sensor.ebike_charger_connected
last_tour_distance_entity: sensor.bosch_ebike_last_activity_distance
charge_power_entity: sensor.ebike_smart_plug_power
range_entity: sensor.cx_estimated_range_current
charge_switch_entity: switch.ebike_smart_plug
target_soc_entity: input_number.ebike_target_soc
```

**Ce que la carte affiche :**

- **Photo du vélo** avec upload intégré dans l'éditeur de carte (choisir l'image, la carte écrit le chemin elle-même). Alternativement, référencement classique via `/config/www/` et `/local/fichier.jpg`. Placeholder avec une icône de vélo tant que rien n'est défini.
- **Tuile de kilométrage** et, en option, **distance de la dernière sortie**, **puissance de charge en watts**
- **Autonomie restante estimée** sous forme de tuile (`≈ 62 km`) — automatique dès que le capteur « Autonomie estimée (actuelle) » existe, ou explicitement via `range_entity`. Comme pour les capteurs, c'est une **estimation**.
- **Pastilles d'état** pour l'état de charge et le pourcentage de batterie
- **Curseur de SoC cible** qui définit la valeur d'un `input_number`
- **Boutons Start et Stop** avec confirmation à deux clics pour le Stop (protection contre les erreurs de manipulation)
- **Barre de batterie** en bas, qui passe à l'orange sous 35 % et au rouge sous 15 %
- **Liste d'entretien** avec autant de tâches librement définissables que tu veux (huiler la chaîne, entretien, vérifier les freins, …) – dans l'éditeur, à choisir parmi 11 suggestions ou en texte libre. Par tâche, déclenchement via un intervalle en km ou en jours. Elles apparaissent automatiquement dans le tableau de bord dès qu'elles sont dues dans les prochains **500 km** ou **30 jours** – les entrées en retard en rouge, celles bientôt dues en jaune, triées par urgence. Avec un bouton de validation vert par ligne, tu peux marquer une tâche directement comme « terminée ». **Stockage dans Home Assistant** (`/config/.storage/`, par vélo) au lieu du cache du navigateur : les entrées survivent à un changement de navigateur, sont synchronisées sur tous les appareils et peuvent aussi être gérées depuis des automatisations via les services HA `bosch_ebike.add_maintenance`, `bosch_ebike.update_maintenance`, `bosch_ebike.complete_maintenance` et `bosch_ebike.remove_maintenance`. Dans l'éditeur de carte, tu choisis le vélo dans un menu déroulant ; les entretiens correspondants apparaissent juste en dessous et sont enregistrés en direct dans le backend.
- **Comparaison CO₂ et coûts de carburant** avec la voiture : deux tuiles « Total » et « Dernière sortie » avec les kg de CO₂ et les € économisés. Dans l'éditeur, tu choisis le véhicule de comparaison parmi 7 presets réalistes (citadine/berline/SUV, chacun essence ou diesel, plus voiture électrique avec électricité verte) ; en option, tu peux remplacer le prix du carburant/de l'électricité par litre/kWh.

**Prérequis pour la fonctionnalité complète :**

- Une **passerelle ESPHome Bosch eBike** en fonctionnement pour le niveau de batterie, le kilométrage et la détection de charge
- Une **prise connectée** (Shelly, Tasmota, Fritz!DECT, etc.) qui apparaît dans HA comme `switch.*` et, en option, comme capteur de puissance `sensor.*_power`, si tu veux le Start/Stop et la puissance de charge
- Un `input_number.*` avec une plage de 0-100, si tu veux utiliser le curseur de SoC cible

**L'arrêt automatique au SoC cible** n'est volontairement pas implémenté dans la carte elle-même, mais sous forme d'automatisation HA, afin que tu puisses définir librement les tolérances, les conditions horaires ou la logique multi-appareils. Exemple d'automatisation :

```yaml
alias: eBike arrêt auto au SoC cible
trigger:
  - platform: numeric_state
    entity_id: sensor.ebike_battery_soc_live
    above: input_number.ebike_target_soc
action:
  - service: switch.turn_off
    target:
      entity_id: switch.ebike_smart_plug
mode: single
```

### Articles Wikipédia le long de l'itinéraire

Sur la carte Lovelace, il y a une bascule 📚 dans les commandes de la carte. Quand elle est activée, la carte cherche tous les 2 km le long de l'itinéraire parcouru des articles Wikipédia à proximité et les affiche sous forme de marqueurs (i). Un clic ouvre un petit popup avec le titre, une image d'aperçu, une courte description et un lien vers l'article complet.

- **La langue** suit le paramètre de langue de HA ; en cas de résultat vide, l'anglais est utilisé en repli
- **Maximum 30 marqueurs** par sortie, les zones denses sont regroupées
- **L'état de la bascule et les résultats** sont mis en cache dans le navigateur (`localStorage`) ; lors d'un changement de sortie, des données fraîches sont récupérées
- **Note de confidentialité** : lors de l'activation de la couche, des coordonnées de points d'appui de l'itinéraire sont envoyées à l'API Wikipédia ; la couche est désactivée par défaut

### Dépannage

| Problème | Solution |
|----------|----------|
| Pas d'entités après la configuration | Activer l'interrupteur de partage de données dans l'eBike Manager (étape 5) |
| BES2 : succès signalé, mais 0 vélo | Activer le partage de données via le lien eBike Connect ci-dessus |
| « Client non trouvé » à la connexion | Utiliser « Service aktivieren » dans l'eBike Manager (étape 4) et vérifier les fautes de frappe/espaces du Client-ID |
| « Échec de la configuration, nouvel essai » après un redémarrage, ou le Client-ID n'existe plus chez Bosch | Depuis v1.19.64, Home Assistant demande de te reconnecter (Paramètres → Appareils et services → Bosch eBike). Le Client-ID peut y être modifié : si l'app n'existe plus dans le portail, enregistre d'abord une nouvelle app (étape 1) et saisis son Client-ID. Les entités et les réglages sont conservés |
| « Invalid state » / le retour échoue | « My Home Assistant » est-il activé dans HA ? La Redirect URI dans le portail doit être `https://my.home-assistant.io/redirect/oauth` |
| « Invalid parameters are given » en cliquant sur « Service aktivieren », ou « Invalid parameter: redirect_uri » de Bosch lors de l'autorisation | As-tu inversé Redirect URI et Login URL dans le portail Bosch ? Vérifie l'étape 1 - les deux sont des adresses `my.home-assistant.io` qui se ressemblent ; chaque valeur doit aller dans le champ portant le nom correspondant |
| Kilométrage anormalement élevé | L'odomètre est fourni en mètres et converti automatiquement en km |
| Données d'activité manquantes | Vérifie que le partage des activités est actif dans le portail Flow |
| Token non accepté | Vérifie que le Client-ID a été saisi correctement |

---

### Capteurs disponibles

#### Capteurs du vélo
| Capteur | Unité | Description |
|---------|-------|-------------|
| Odometer | km | Kilométrage total |
| Motor Total Hours | h | Durée de fonctionnement totale du moteur |
| Motor Assist Hours | h | Durée de fonctionnement du moteur avec assistance |
| Max Assist Speed | km/h | Vitesse maximale d'assistance |
| Active Assist Modes | - | Liste des modes d'assistance actifs |
| Walk Assist Speed | km/h | Vitesse de l'aide à la poussée |
| Next Service Odometer | km | Kilométrage du prochain entretien |
| Estimated Range (Full Battery) | km | Autonomie estimée avec batterie pleine (d'après la conso moyenne, estimation !) |
| Estimated Range (Current) | km | Autonomie restante estimée (SoC en direct requis, estimation !) |
| Last Charge Energy | Wh | Énergie de la dernière session de charge (SoC en direct requis) |
| Total Charged Energy | Wh | Somme de toutes les charges, pour le tableau de bord Énergie (SoC en direct requis) |

#### Capteurs de batterie (par batterie)
| Capteur | Unité | Description |
|---------|-------|-------------|
| Wh Lifetime | Wh | Wattheures fournis sur la durée de vie |
| Charge Cycles | - | Cycles de charge totaux |
| Cycles On Bike | - | Cycles de charge sur le vélo |
| Cycles Off Bike | - | Cycles de charge externes |

#### Capteurs d'activité (dernière sortie)
| Capteur | Unité | Description |
|---------|-------|-------------|
| Last Ride Title | - | Nom de la sortie |
| Last Ride Date | - | Date/heure |
| Last Ride Distance | km | Distance |
| Last Ride Duration | min | Durée de conduite (sans les arrêts) |
| Last Ride Avg/Max Speed | km/h | Vitesse moyenne/maximale |
| Last Ride Avg/Max Cadence | rpm | Cadence |
| Last Ride Avg/Max Rider Power | W | Puissance du cycliste |
| Last Ride Calories | kcal | Calories brûlées |
| Last Ride Elevation Gain/Loss | m | Dénivelé (montée/descente) |

#### Statistiques globales (sur toutes les sorties)
| Capteur | Unité | Description |
|---------|-------|-------------|
| Total Rides | - | Nombre total de sorties |
| Total Distance (Activities) | km | Distance totale de toutes les sorties |
| Total Ride Duration | h | Temps de conduite total |
| Total Calories | kcal | Calories brûlées au total |
| Total Elevation Gain | m | Dénivelé total |
| Avg Speed (All Rides) | km/h | Vitesse moyenne sur toutes les sorties |
| Avg Rider Power (All Rides) | W | Puissance moyenne du cycliste |
| Avg Cadence (All Rides) | rpm | Cadence moyenne |

#### Boutons
| Bouton | Description |
|--------|-------------|
| Import All GPS Data | Exporte les traces GPS de toutes les sorties en fichiers GPX |
| Import Latest GPS Data | Exporte la trace GPS de la dernière sortie en GPX |

> **Emplacement de stockage :** Les fichiers GPX exportés sont enregistrés localement dans le répertoire de configuration de Home Assistant sous :
> ```
> /config/bosch_ebike_gps/
> ```

#### 🆕 Entités Data Act étendues (à partir de la v1.18.0)

Ces entités proviennent de catégories Bosch Data Act supplémentaires (service d'autonomie, carnet d'entretien numérique, Bike Pass, diagnostic). **Elles nécessitent leur propre partage de données distinct dans le portail Flow** (voir la remarque ci-dessous).

| Entité | Type/unité | Description |
|--------|------------|-------------|
| Reachable Range {Eco/Tour/eMTB/Turbo} | sensor / km | Estimation officielle Bosch de l'autonomie par mode d'assistance (un capteur par mode actif) |
| Range Band | sensor / texte | Les mêmes valeurs Bosch en une seule, du mode d'assistance le plus bas au plus haut (par exemple « 37–80 km »), comme dans l'app Flow |
| Next Service Date | sensor / date | Prochaine révision sous forme de date (complète le Next Service Odometer en km) |
| State of Health | sensor / % | État de santé de la batterie par batterie, issu du carnet d'entretien numérique |
| Measured Capacity | sensor / Wh | Capacité de batterie mesurée par le revendeur, par batterie |
| Theft Reported | binary_sensor | Indique si un vol a été signalé pour le vélo (issu du Bike Pass) |
| Last Known Location | device_tracker | Dernière position connue en cas de vol signalé (issu du Bike Pass) |
| Software Update Available | binary_sensor | Indique si une mise à jour logicielle est disponible pour le vélo |
| Lifetime Distance {mode} | sensor / km | Distance sur la durée de vie par mode d'assistance (issue du carnet d'entretien) |
| Lifetime Energy {mode} | sensor / Wh | Énergie sur la durée de vie par mode d'assistance (issue du carnet d'entretien) |
| Last Service Date | sensor / date | Date de la dernière révision |
| Last Service Dealer | sensor | Revendeur de la dernière révision |
| Last Service Odometer | sensor / km | Kilométrage lors de la dernière révision |
| Components | sensor (diagnostic) | Composants installés selon le diagnostic |
| Last Ride Start Odometer | sensor / km | Kilométrage de départ de la dernière sortie |
| Last Ride Max Altitude | sensor / m | Altitude maximale de la dernière sortie |

> **⚠️ Remarque importante sur ces entités :** Ces catégories de données supplémentaires nécessitent leur **propre partage de données Data Act distinct dans le portail Flow** – elles ne sont pas couvertes automatiquement par le consentement de base. De plus :
> - La **localisation en cas de vol** (`Last Known Location`) n'est **renseignée que lorsqu'un vol a été signalé** – il n'y a **aucun suivi de position continu**.
> - L'**état de santé de la batterie (State of Health)** et la capacité mesurée ne sont **disponibles qu'après une mesure de capacité chez le revendeur**.
> - Les données du **carnet d'entretien et des rapports client** (Last Service, valeurs sur la durée de vie) n'apparaissent que si de tels enregistrements existent.
>
> Sinon, ces entités affichent « inconnu » – c'est **voulu** (by design).

---

### Licence

Licence MIT – voir [LICENSE](LICENSE) pour les détails.

### Crédits

Créé par [Volker Hauffe](https://github.com/Xunil99).

**Julian ([@JulianHock](https://github.com/JulianHock)) a créé les cartes de tableau de bord complémentaires [ebike-cards](https://github.com/JulianHock/ebike-cards) et corrigé les durées du Trick Check ([PR #93](https://github.com/Xunil99/ha-bosch-ebike/pull/93)).** Merci !

Cette intégration utilise l'[API officielle Bosch eBike Data Act](https://portal.bosch-ebike.com/data-act).
