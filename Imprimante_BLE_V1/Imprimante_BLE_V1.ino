// =====================================================================
//  Imprimante_BLE_V1
//  Reçoit en Bluetooth (BLE) une image déjà tramée par l'app iPhone,
//  la garde en mémoire et l'imprime sur la Caysn T7 (TTL 9600 bauds).
//  Bouton : réimprime le dernier ticket. 3 LEDs : Bluetooth, activité, problème.
//
//  Protocole (caractéristique « Données ») :
//    en-tête 8 octets : 'T' 'K' version(1) largeur(48) hauteurL hauteurH 0 0
//    puis hauteur × 48 octets (1 bit par point, bit fort = point de gauche, 1 = noir)
//  Caractéristique « État » (notifications texte) :
//    PRET, RECU nn, IMPRESSION, FINI, PAPIER, INCOMPLET, OCCUPE, ERREUR TAILLE
// =====================================================================

#include <BLEDevice.h>
#include <BLEServer.h>
#include <BLEUtils.h>
#include <BLE2902.h>

// ---------- Broches (choisies selon la carte compilée) ----------
#if CONFIG_IDF_TARGET_ESP32C3
// ESP32-C3 SuperMini (éviter GPIO2, 8, 9 : broches de démarrage)
#define IMP        Serial1
#define RX2        20   // TX imprimante (J2-2)
#define TX2         7   // RX imprimante (J2-3) ; pas 21 : la ROM y écrit son journal au démarrage
#define DTR_IMP    10   // DTR imprimante (J2-1)
#define BTN_REIMP   6   // bouton réimpression -> GND
#define LED_BLEU    3   // Bluetooth
#define LED_VERT    4   // activité
#define LED_ROUGE   5   // problème
#else
// ESP32 classique (DevKit)
#define IMP        Serial2
#define RX2        16   // TX imprimante (J2-2)
#define TX2        17   // RX imprimante (J2-3)
#define DTR_IMP     4   // DTR imprimante (J2-1)
#define BTN_REIMP  32   // bouton réimpression -> GND
#define LED_BLEU   25   // Bluetooth
#define LED_VERT   26   // activité
#define LED_ROUGE  27   // problème
#endif

// ---------- Réglages ----------
#define BAUD_IMP        9600
#define LARGEUR_OCTETS  48      // 384 points
#define MAX_LIGNES      1600    // 20 cm max (76,8 Ko)
#define LIGNES_BLOC     24      // GS v 0 par blocs de 24 lignes
#define DENSITE_IMAGE   0x1F
#define DENSITE_TEXTE   0x0E
#define AVANCE_FIN      4       // lignes d'avance après le ticket
#define TIMEOUT_RECEP  10000    // ms sans données -> ticket incomplet (Windows/iOS font parfois des pauses de plusieurs s)
#define DUREE_ERREUR    5000    // ms de rouge fixe après une erreur
#define ANTI_REBOND     50
#define PERIODE_PAPIER  5000    // vérification du papier au repos
#define UTILISER_DTR    0       // inutile à 9600, à mettre à 1 si 115200
#define DTR_OCCUPE      HIGH    // niveau « occupé » (à vérifier si UTILISER_DTR)

#define NOM_BLE       "Imprimante-Tickets"
#define UUID_SERVICE  "4b9131c3-c9c5-4a1d-9c7a-1a2b3c4d5e01"
#define UUID_DONNEES  "4b9131c3-c9c5-4a1d-9c7a-1a2b3c4d5e02"
#define UUID_ETAT     "4b9131c3-c9c5-4a1d-9c7a-1a2b3c4d5e03"

// ---------- Machine à états ----------
enum Etat { ATTENTE, RECEPTION, IMPRESSION, FIN };
volatile Etat etat = ATTENTE;

// ---------- Image ----------
uint8_t* image = nullptr;
volatile uint16_t hauteur = 0;           // lignes de l'image en cours
volatile uint32_t octetsAttendus = 0;
volatile uint32_t octetsRecus = 0;
volatile unsigned long dernierPaquet = 0;
volatile bool imageValide = false;       // une image complète est en mémoire
volatile bool erreurTaille = false;
volatile bool refusOccupe = false;
volatile bool demandeTest = false;       // "TEST" reçu : imprimer un motif

// ---------- Impression ----------
uint16_t ligneImpr = 0;      // première ligne du bloc en cours
uint16_t lignesBloc = 0;
uint32_t posBloc = 0;        // octets du bloc déjà envoyés
bool enteteBloc = false;     // en-tête GS v 0 du bloc déjà envoyé

// ---------- Divers ----------
BLECharacteristic* carEtat = nullptr;
volatile bool connecte = false;
bool papierAbsent = false;
unsigned long finErreur = 0;
unsigned long dernierPapier = 0;
int dernierPourcent = -1;
int etatBtn = HIGH;
int lectureBtn = HIGH;
unsigned long changeBtn = 0;
unsigned long debutImpr = 0;

// =====================================================================
void envoyerEtat(const char* texte) {
  Serial.print("[ETAT] ");
  Serial.println(texte);
  if (carEtat != nullptr && connecte) {
    carEtat->setValue((uint8_t*)texte, strlen(texte));
    carEtat->notify();
  }
}

// ---------- Callbacks Bluetooth ----------
class RappelsServeur : public BLEServerCallbacks {
  void onConnect(BLEServer* s) {
    connecte = true;
  }
  void onDisconnect(BLEServer* s) {
    connecte = false;
    BLEDevice::startAdvertising();   // redevenir visible
  }
};

class RappelsDonnees : public BLECharacteristicCallbacks {
  void onWrite(BLECharacteristic* c) {
    uint8_t* d = c->getData();
    size_t n = c->getLength();
    if (n == 0) return;

    if (etat == IMPRESSION || etat == FIN) {   // occupé : on refuse
      refusOccupe = true;
      return;
    }

    // Commande de test : les 4 lettres "TEST" (hex 54455354)
    if (n == 4 && memcmp(d, "TEST", 4) == 0) {
      demandeTest = true;
      return;
    }

    size_t debut = 0;
    // Nouvel en-tête : on (re)commence une image
    if (n >= 8 && d[0] == 'T' && d[1] == 'K' && d[2] == 1) {
      uint16_t h = d[4] | (d[5] << 8);
      if (d[3] != LARGEUR_OCTETS || h == 0 || h > MAX_LIGNES) {
        erreurTaille = true;
        etat = ATTENTE;
        return;
      }
      hauteur = h;
      octetsAttendus = (uint32_t)h * LARGEUR_OCTETS;
      octetsRecus = 0;
      imageValide = false;
      etat = RECEPTION;
      debut = 8;
    }

    if (etat != RECEPTION) return;   // données sans en-tête : ignorées

    size_t reste = octetsAttendus - octetsRecus;
    size_t aCopier = n - debut;
    if (aCopier > reste) aCopier = reste;
    memcpy(image + octetsRecus, d + debut, aCopier);
    octetsRecus += aCopier;
    dernierPaquet = millis();
  }
};

// =====================================================================
// Statut papier (DLE EOT 4). Renvoie true si le papier manque.
bool verifierPapier() {
  while (IMP.available()) IMP.read();   // vider (statut auto ASB)
  IMP.write(0x10);
  IMP.write(0x04);
  IMP.write(0x04);
  unsigned long t0 = millis();
  int reponse = -1;
  // Sortir dès que l'octet de statut arrive (quelques ms) : avant, on attendait
  // toujours 200 ms toutes les 5 s, et un appui court sur le bouton était perdu.
  while (millis() - t0 < 200 && reponse < 0) {
    while (IMP.available()) {
      int b = IMP.read();
      if ((b & 0x93) == 0x12) reponse = b;    // forme d'un octet de statut
    }
  }
  if (reponse < 0) return false;   // pas de réponse : on ne bloque pas
  return (reponse & 0x60) != 0;    // bits 5-6 : fin de papier
}

void majPapier(bool absent) {
  if (absent && !papierAbsent) envoyerEtat("PAPIER");
  if (!absent && papierAbsent) envoyerEtat("PRET");
  papierAbsent = absent;
}

void commencerImpression() {
  majPapier(verifierPapier());
  if (papierAbsent) {
    etat = ATTENTE;
    return;
  }
  IMP.write(0x1B); IMP.write('@');                    // ESC @
  IMP.write(0x12); IMP.write(0x23); IMP.write(DENSITE_IMAGE);  // DC2 #
  ligneImpr = 0;
  enteteBloc = false;
  debutImpr = millis();
  etat = IMPRESSION;
  envoyerEtat("IMPRESSION");
  Serial.printf("Impression de %u lignes\n", hauteur);
}

// Envoie un morceau d'image à chaque tour de loop() (non bloquant)
void continuerImpression() {
  if (UTILISER_DTR && digitalRead(DTR_IMP) == DTR_OCCUPE) return;

  if (ligneImpr >= hauteur) {
    if (IMP.availableForWrite() < 8) return;
    IMP.write(0x12); IMP.write(0x23); IMP.write(DENSITE_TEXTE);
    IMP.write(0x1B); IMP.write('d'); IMP.write(AVANCE_FIN);  // ESC d n
    etat = FIN;
    return;
  }

  if (!enteteBloc) {
    if (IMP.availableForWrite() < 8) return;
    lignesBloc = hauteur - ligneImpr;
    if (lignesBloc > LIGNES_BLOC) lignesBloc = LIGNES_BLOC;
    uint8_t entete[8] = {0x1D, 0x76, 0x30, 0, LARGEUR_OCTETS, 0,
                         (uint8_t)(lignesBloc & 0xFF), (uint8_t)(lignesBloc >> 8)};
    IMP.write(entete, 8);
    enteteBloc = true;
    posBloc = 0;
    return;
  }

  uint32_t tailleBloc = (uint32_t)lignesBloc * LARGEUR_OCTETS;
  int place = IMP.availableForWrite();
  if (place <= 0) return;
  uint32_t n = tailleBloc - posBloc;
  if (n > (uint32_t)place) n = place;
  IMP.write(image + (uint32_t)ligneImpr * LARGEUR_OCTETS + posBloc, n);
  posBloc += n;
  if (posBloc >= tailleBloc) {
    ligneImpr += lignesBloc;
    enteteBloc = false;
  }
}

// ---------- Bouton ----------
bool boutonAppuye() {
  int l = digitalRead(BTN_REIMP);
  if (l != lectureBtn) {
    lectureBtn = l;
    changeBtn = millis();
  }
  if (millis() - changeBtn > ANTI_REBOND && l != etatBtn) {
    etatBtn = l;
    if (etatBtn == LOW) return true;   // front d'appui
  }
  return false;
}

// ---------- LEDs ----------
void majLeds() {
  unsigned long t = millis();
  // Bleue : fixe = connecté, clignote lentement = en attente de connexion
  digitalWrite(LED_BLEU, connecte ? HIGH : ((t / 500) % 2));
  bool probleme = papierAbsent || t < finErreur;   // plus de papier ou erreur récente
  bool occupe = (etat != ATTENTE);                 // réception ou impression
  // Verte : allumée seulement quand tout est prêt à imprimer
  digitalWrite(LED_VERT, (!occupe && !probleme) ? HIGH : LOW);
  // Rouge : clignote pendant réception / impression, fixe en cas de problème
  if (probleme) digitalWrite(LED_ROUGE, HIGH);
  else if (occupe) digitalWrite(LED_ROUGE, (t / 250) % 2);
  else digitalWrite(LED_ROUGE, LOW);
}

// =====================================================================
void setup() {
  Serial.begin(115200);
  IMP.setTxBufferSize(1024);
  IMP.begin(BAUD_IMP, SERIAL_8N1, RX2, TX2);

  pinMode(DTR_IMP, INPUT);
  pinMode(BTN_REIMP, INPUT_PULLUP);
  pinMode(LED_BLEU, OUTPUT);
  pinMode(LED_VERT, OUTPUT);
  pinMode(LED_ROUGE, OUTPUT);

  image = (uint8_t*)malloc((uint32_t)MAX_LIGNES * LARGEUR_OCTETS);
  if (image == nullptr) {
    Serial.println("ERREUR : memoire insuffisante");
    while (true) {                       // rouge fixe : bloqué
      digitalWrite(LED_ROUGE, HIGH);
      delay(1000);
    }
  }

  IMP.write(0x1B); IMP.write('@');   // init imprimante

  BLEDevice::init(NOM_BLE);
  BLEDevice::setMTU(517);
  BLEServer* serveur = BLEDevice::createServer();
  serveur->setCallbacks(new RappelsServeur());
  BLEService* service = serveur->createService(UUID_SERVICE);

  BLECharacteristic* carDonnees = service->createCharacteristic(
      UUID_DONNEES,
      BLECharacteristic::PROPERTY_WRITE | BLECharacteristic::PROPERTY_WRITE_NR);
  carDonnees->setCallbacks(new RappelsDonnees());

  carEtat = service->createCharacteristic(
      UUID_ETAT,
      BLECharacteristic::PROPERTY_READ | BLECharacteristic::PROPERTY_NOTIFY);
  carEtat->addDescriptor(new BLE2902());
  carEtat->setValue("PRET");

  service->start();
  BLEAdvertising* pub = BLEDevice::getAdvertising();
  pub->addServiceUUID(UUID_SERVICE);
  pub->setScanResponse(true);
  BLEDevice::startAdvertising();

  Serial.println("Imprimante_BLE_V1 prete, visible : " NOM_BLE);
}

void loop() {
  static bool etaitConnecte = false;
  if (connecte != etaitConnecte) {
    etaitConnecte = connecte;
    Serial.println(connecte ? "iPhone connecte" : "iPhone deconnecte");
    if (connecte) {
      delay(500);   // laisser l'iPhone s'abonner aux notifications
      envoyerEtat(papierAbsent ? "PAPIER" : "PRET");
    }
  }

  if (erreurTaille) {
    erreurTaille = false;
    finErreur = millis() + DUREE_ERREUR;
    envoyerEtat("ERREUR TAILLE");
  }
  if (refusOccupe) {
    refusOccupe = false;
    envoyerEtat("OCCUPE");
  }
  if (demandeTest) {
    demandeTest = false;
    if (etat == ATTENTE) {
      // Motif de test : 24 lignes noires puis 24 lignes en damier
      hauteur = 48;
      for (uint32_t i = 0; i < 24UL * LARGEUR_OCTETS; i++) image[i] = 0xFF;
      for (uint16_t l = 24; l < 48; l++)
        for (uint16_t o = 0; o < LARGEUR_OCTETS; o++)
          image[(uint32_t)l * LARGEUR_OCTETS + o] = ((l / 4 + o) % 2) ? 0xFF : 0x00;
      octetsAttendus = octetsRecus = 48UL * LARGEUR_OCTETS;
      imageValide = true;
      Serial.println("Test");
      commencerImpression();
    }
  }

  bool appui = boutonAppuye();

  switch (etat) {
    case ATTENTE:
      if (appui) {
        if (imageValide) {
          Serial.println("Reimpression");
          commencerImpression();
        } else {
          finErreur = millis() + 600;   // rien à réimprimer : bref clignotement
        }
      } else if (millis() - dernierPapier > PERIODE_PAPIER) {
        dernierPapier = millis();
        majPapier(verifierPapier());
      }
      break;

    case RECEPTION: {
      if (octetsRecus >= octetsAttendus) {
        imageValide = true;
        dernierPourcent = -1;
        Serial.printf("Recu %u lignes (%lu octets)\n", hauteur, (unsigned long)octetsRecus);
        commencerImpression();
        break;
      }
      int pourcent = (int)(octetsRecus * 100UL / octetsAttendus);
      if (pourcent / 10 != dernierPourcent / 10) {
        dernierPourcent = pourcent;
        char txt[16];
        snprintf(txt, sizeof(txt), "RECU %d", pourcent);
        envoyerEtat(txt);
      }
      // Lire dernierPaquet AVANT millis() : un paquet peut arriver entre les deux
      // (tâche Bluetooth), et millis() - dernierPaquet deviendrait négatif → énorme.
      unsigned long derPaquet = dernierPaquet;
      if (millis() - derPaquet > TIMEOUT_RECEP) {
        etat = ATTENTE;
        dernierPourcent = -1;
        finErreur = millis() + DUREE_ERREUR;
        char txtInc[32];   // ex. "INCOMPLET 12/48" : octets reçus / attendus
        snprintf(txtInc, sizeof(txtInc), "INCOMPLET %lu/%lu",
                 (unsigned long)octetsRecus, (unsigned long)octetsAttendus);
        envoyerEtat(txtInc);
      }
      break;
    }

    case IMPRESSION:
      continuerImpression();
      break;

    case FIN:
      IMP.flush();
      Serial.printf("Fini en %lu s\n", (millis() - debutImpr) / 1000);
      envoyerEtat("FINI");
      dernierPapier = millis();
      etat = ATTENTE;
      break;
  }

  majLeds();
}
