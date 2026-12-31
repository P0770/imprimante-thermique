// ===================== Imprimante_PontTest_V1 =====================
// ESP32 (DevKit) <-> imprimante thermique (TTL 9600 bauds)
// - Au démarrage : imprime "ESP32 OK" (test du câblage)
// - Ensuite : pont USB (PC) -> imprimante, pour envoyer les tests depuis le PC
// - Affiche sur le moniteur série les changements de la broche DTR (occupé)

// ===================== Broches =====================
#define RX2 16        // <- TX imprimante (via pont 10k/20k si 5 V)
#define TX2 17        // -> RX imprimante
#define DTR_IMP 4     // <- DTR imprimante (via pont 10k/20k si 5 V)

// ===================== Réglages =====================
const unsigned long baudPC = 9600;   // même vitesse que l'imprimante : le PC est freiné naturellement
const unsigned long baudImp = 9600;

// ===================== Variables =====================
int dtrMem = -1;

void setup() {
  Serial.begin(baudPC);
  Serial2.begin(baudImp, SERIAL_8N1, RX2, TX2);
  pinMode(DTR_IMP, INPUT);
  delay(500);

  Serial2.write(0x1B); Serial2.write('@');   // ESC @ : init
  Serial2.print("ESP32 OK\n\n\n");
  Serial.println("Pont pret");
}

void loop() {
  // PC -> imprimante
  while (Serial.available()) {
    Serial2.write(Serial.read());
  }

  // imprimante -> PC (statut)
  while (Serial2.available()) {
    Serial.write(Serial2.read());
  }

  // changement de DTR
  int dtr = digitalRead(DTR_IMP);
  if (dtr != dtrMem) {
    Serial.print("[DTR=");
    Serial.print(dtr);
    Serial.println("]");
    dtrMem = dtr;
  }
}
