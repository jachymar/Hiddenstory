/*
 * Laserová závora - Arduino SLAVE
 * I2C adresa: 13
 * Cooldown alarmu: 16s
 * I2C Alert čas (stav 1): 17s
 * Dynamická detekce: korelace zapnutí laseru a LDR + adaptace na okolní světlo
 */

#include <Wire.h>
#include <SoftwareSerial.h>

const byte I2C_SLAVE_ADDR = 13;
const int LEBKA_RX_PIN = 10; // Laser RX <- Lebka TX
const int LEBKA_TX_PIN = 11; // Laser TX -> Lebka RX
SoftwareSerial lebkaSerial(LEBKA_RX_PIN, LEBKA_TX_PIN);

const int PIN_LASER = 9;   
const int PIN_LDR = A0;    
const int PIN_BTN1 = 2;    
const int PIN_BTN2 = 3;    
// Tlačítko (páčka) módu odstraněno

/* --- DYNAMICKÁ DETEKCE LASERU A OKOLNÍHO SVĚTLA --- */
const int MIN_LASER_SKOK = 15;             // Minimální souběžný nárůst LDR při zapnutí laseru
const int MIN_POKLES_PRERUSENI = 10;       // Minimální absolutní pokles pro vyhlášení přerušení
const int PRERUSENI_PROCENT = 55;          // Pokles pod sledovanou hladinu (% z naměřeného přínosu laseru)
const int NAVRAT_PROCENT = 70;             // Nárůst nad pozadí pro návrat z alignment módu (% z přínosu)
const unsigned long DOBA_PRERUSENI_MS = 80;  // Odrušení krátkých zákmitů při přerušení
const unsigned long DOBA_NAVRATU_MS = 100;   // Potvrzení stabilního návratu v alignment módu
const unsigned long ADAPT_INTERVAL_MS = 100; // Interval průběžné adaptace na světlo v místnosti

const unsigned long COOLDOWN = 16000;      
const unsigned long I2C_ALERT_TIME = 17000; 
const int MAX_FAILURES = 5;         
const int SENSOR_STABILIZE = 100;    

struct DiagLaser {
  uint8_t status;
  uint8_t laser_on;
  uint16_t ldr_val;
  uint8_t fails;
} __attribute__((packed));

DiagLaser myTelemetry;

enum LaserStav {
  LASER_STAV_VYPNUTY = 0,
  LASER_STAV_NABEH,
  LASER_STAV_STABILIZACE,
  LASER_STAV_SVITI,
  LASER_STAV_ZHASINA,
  LASER_STAV_ALIGNMENT
};

LaserStav laserStav = LASER_STAV_VYPNUTY;
uint8_t efektKrok = 0;
int efektJas = 0;
unsigned long efektCas = 0;
unsigned long casPosledniAdaptace = 0;
unsigned long casPreruseni = 0;
unsigned long casNavratu = 0;

int ldrBaseline = 0;          // Hodnota LDR bez laseru změřená těsně před zapnutím
int ldrExpected = 0;          // Dynamicky sledovaná hladina při svítícím laseru (včetně světla v místnosti)
int laserDelta = MIN_LASER_SKOK;         // Aktuálně změřený příspěvek samotného laseru
int lastKnownLaserDelta = MIN_LASER_SKOK; // Poslední ověřený příspěvek laseru pro alignment

unsigned long cooldownTimer = 0;
unsigned long i2cTimer = 0;      
int failCounter = 0;
bool isCoolingDown = false;
bool alignmentMode = false;
bool buttonsPressed = false;
bool laserIsOn = false;
bool laserEnabled = false; // Laser je povolen Masterem (dveře otevřeny > 15s nebo pracovní mód)
bool pracovniMod = false; // Příznak pro pracovní mód
unsigned long laserOnTime = 0;

volatile bool targetLaserEnabled = false;
volatile bool targetPracovniMod = false;
volatile bool ignoreLaserDet = false;

volatile byte i2cStatus = 0;
byte lastStatusPrint = 255;
int ldrValue = 0;
volatile byte i2c_req = 0;
char lastLog[30] = "Start";

// Forward deklarace funkcí
void Log(const char* txt);
int prectiLdrPrumer(uint8_t pocetVzorku);
void zahajZapnutiLaseru(unsigned long ted);
void zahajZhasnutiLaseru(unsigned long ted);
void obsluzStavLaseru(unsigned long ted);
void triggerAlarm();
void checkStatusPrint();

// Fronta pro předávání příkazů na Lebku přes UART (aby se žádný příkaz nepřepsal)
#define BRIDGE_QUEUE_SIZE 8
volatile char bridgeQueue[BRIDGE_QUEUE_SIZE];
volatile uint8_t bridgeQueueHead = 0;
volatile uint8_t bridgeQueueTail = 0;

void pushBridgeCmd(char c) {
  uint8_t nextHead = (bridgeQueueHead + 1) % BRIDGE_QUEUE_SIZE;
  if (nextHead != bridgeQueueTail) {
    bridgeQueue[bridgeQueueHead] = c;
    bridgeQueueHead = nextHead;
  }
}

char popBridgeCmd() {
  if (bridgeQueueHead == bridgeQueueTail) return 0;
  char c = bridgeQueue[bridgeQueueTail];
  bridgeQueueTail = (bridgeQueueTail + 1) % BRIDGE_QUEUE_SIZE;
  return c;
}

// Přidáme bezpečné buffery pro I2C přenos bez Stringů uvnitř přerušení
volatile char safeLebkaStatus[4] = "0";
volatile char safeLebkaData[40] = "0,0,0,0,0,0";
volatile char safeLebkaLog[35] = "Start";

unsigned long lastLebkaPoll = 0;
unsigned long lastLebkaResponseTime = 0;

void pollLebkaBridge() {
  // Odeslání požadavku z fronty do Lebky
  char nextCmd = popBridgeCmd();
  if (nextCmd != 0) {
    lebkaSerial.write(nextCmd);
  }

  // Příjem dat z Lebky
  static String recvBuffer = "";
  while (lebkaSerial.available()) {
    char c = lebkaSerial.read();
    if (c == '\n') {
      String msg = recvBuffer;
      recvBuffer = "";
      msg.trim();
      if (msg.length() == 0) continue;

      lastLebkaResponseTime = millis();

      if (msg.indexOf(',') != -1) {
        // Telemetrie: stavHry,crystals_mask,k1,k2,k3,lock
        int c1 = msg.indexOf(',');
        int c2 = msg.indexOf(',', c1 + 1);
        int mask = (c2 != -1) ? msg.substring(c1 + 1, c2).toInt() : 0;
        
        noInterrupts();
        strncpy((char*)safeLebkaData, msg.c_str(), 39);
        safeLebkaData[39] = '\0';
        strcpy((char*)safeLebkaStatus, (mask == 7) ? "2" : "0");
        interrupts();
      } else if (msg.startsWith("LOG:")) {
        noInterrupts();
        strncpy((char*)safeLebkaLog, msg.substring(4).c_str(), 34);
        safeLebkaLog[34] = '\0';
        interrupts();
      } else if (msg == "OK") {
        // Potvrzení příkazu
      } else {
        noInterrupts();
        strncpy((char*)safeLebkaStatus, msg.c_str(), 3);
        safeLebkaStatus[3] = '\0';
        interrupts();
      }
    } else {
      if (recvBuffer.length() < 50) {
        recvBuffer += c;
      }
    }
  }

  // Pravidelné cyklické vyčítání z Lebky každých 150 ms
  if (millis() - lastLebkaPoll >= 150) {
    lastLebkaPoll = millis();
    lebkaSerial.write('D');
  }

  // Timeout detekce Lebky (pokud neodpoví déle než 2.5 sekundy, označí se offline)
  if (millis() - lastLebkaResponseTime > 2500 && lastLebkaResponseTime > 0) {
    noInterrupts();
    strcpy((char*)safeLebkaData, "X");
    strcpy((char*)safeLebkaStatus, "X");
    interrupts();
  }
}

void setup() {
  pinMode(PIN_LASER, OUTPUT);
  pinMode(PIN_BTN1, INPUT_PULLUP);
  pinMode(PIN_BTN2, INPUT_PULLUP);
  
  Wire.begin(I2C_SLAVE_ADDR);
  Wire.onRequest(requestEvent); 
  Wire.onReceive(receiveEvent);

  lebkaSerial.begin(9600);
  
  Serial.begin(115200);
  Serial.println(F("--- SYSTEM AKTIVNI ---"));
  
  // Laser startuje vypnutý, dokud Master nepotvrdí otevření dveří nebo pracovní mód
  digitalWrite(PIN_LASER, LOW);
  laserIsOn = false;
  laserEnabled = false;
}

void loop() {
  unsigned long ted = millis();
  pollLebkaBridge();

  // Zpracování změn stavu z I2C přerušení bezpečně ve smyčce loop()
  if (targetPracovniMod != pracovniMod) {
    pracovniMod = targetPracovniMod;
    if (pracovniMod) {
      i2cStatus = 0;
      laserEnabled = true;
      targetLaserEnabled = true;
      isCoolingDown = false;
      alignmentMode = false;
      casPreruseni = 0;
      casNavratu = 0;
      Log("Pracovni mod - laser zapnut, ignoruje preruseni");
      if (!laserIsOn && laserStav != LASER_STAV_NABEH && laserStav != LASER_STAV_STABILIZACE) {
        zahajZapnutiLaseru(ted);
      }
    } else {
      Log("Herni mod - detekce zapnuta");
    }
  }

  if (targetLaserEnabled != laserEnabled && !pracovniMod) {
    laserEnabled = targetLaserEnabled;
    if (laserEnabled) {
      Log("Povel: Laser ZAPNUT (dvere otevreny)");
      if (!laserIsOn && !isCoolingDown && !alignmentMode && !buttonsPressed &&
          laserStav != LASER_STAV_NABEH && laserStav != LASER_STAV_STABILIZACE) {
        zahajZapnutiLaseru(ted);
      }
    } else {
      Log("Povel: Laser VYPNUT (dvere zavreny)");
      zahajZhasnutiLaseru(ted);
      i2cStatus = 0;
      isCoolingDown = false;
      alignmentMode = false;
      casPreruseni = 0;
      casNavratu = 0;
    }
  }

  // Dvojité čtení pro odstranění šumu
  analogRead(PIN_LDR);
  ldrValue = analogRead(PIN_LDR);
  
  bool anyButton = (digitalRead(PIN_BTN1) == LOW || digitalRead(PIN_BTN2) == LOW);

  // Aktualizace telemetrie pro ESP32
  myTelemetry.status = i2cStatus;
  myTelemetry.laser_on = laserIsOn ? 1 : 0;
  myTelemetry.ldr_val = ldrValue;
  myTelemetry.fails = failCounter;

  // --- LOGIKA I2C ALARMU (beze změny směrem k Masteru) ---
  if (i2cStatus == 1 && (ted - i2cTimer >= I2C_ALERT_TIME)) {
    i2cStatus = 0;
  }

  // V pracovním módu nebo když je laser vypnutý (příp. ignorovaný) nesmí být aktivní žádný alarm
  if (pracovniMod || !laserEnabled || ignoreLaserDet) {
    i2cStatus = 0;
  }

  checkStatusPrint();

  // Pokud není laser povolen (dveře zavřeny) a nejsme v pracovním módu, laser zůstává vypnutý
  if (!laserEnabled && !pracovniMod) {
    if (laserStav == LASER_STAV_ZHASINA) {
      obsluzStavLaseru(ted);
    } else if (laserStav != LASER_STAV_VYPNUTY || laserIsOn) {
      digitalWrite(PIN_LASER, LOW);
      laserIsOn = false;
      laserStav = LASER_STAV_VYPNUTY;
    }
    return;
  }

  // --- PRIORITA 1: TLAČÍTKA (Fungují VŽDY pro chvilkové vypnutí laseru) ---
  if (anyButton) {
    if (!buttonsPressed) {
      zahajZhasnutiLaseru(ted);
      isCoolingDown = false;
      alignmentMode = false;
      casPreruseni = 0;
      casNavratu = 0;
      buttonsPressed = true;
    }
    if (laserStav == LASER_STAV_ZHASINA) {
      obsluzStavLaseru(ted);
    } else {
      digitalWrite(PIN_LASER, LOW);
      laserStav = LASER_STAV_VYPNUTY;
      laserIsOn = false;
    }
    return;
  }

  if (buttonsPressed && !anyButton) {
    buttonsPressed = false;
    if (laserEnabled || pracovniMod) {
      zahajZapnutiLaseru(ted);
    }
    return;
  }

  // --- PRIORITA 2: ALIGNMENT MÓD ---
  if (alignmentMode || laserStav == LASER_STAV_ALIGNMENT) {
    digitalWrite(PIN_LASER, HIGH);
    laserIsOn = true;
    laserStav = LASER_STAV_ALIGNMENT;

    // Pokud v místnosti zhasnou světla, pomalu přizpůsobíme spodní základ dolů
    if (ted - casPosledniAdaptace >= ADAPT_INTERVAL_MS) {
      casPosledniAdaptace = ted;
      if (ldrValue < ldrBaseline) {
        int krok = (ldrBaseline - ldrValue) / 4;
        if (krok < 1) krok = 1;
        ldrBaseline -= krok;
      }
    }

    int refDelta = (lastKnownLaserDelta >= MIN_LASER_SKOK) ? lastKnownLaserDelta : MIN_LASER_SKOK;
    int prahNavratu = ldrBaseline + max(MIN_LASER_SKOK, (refDelta * NAVRAT_PROCENT) / 100);
    if (prahNavratu > 1015) prahNavratu = 1015;

    if (ldrValue >= prahNavratu) {
      if (casNavratu == 0) casNavratu = ted;
      if (ted - casNavratu >= DOBA_NAVRATU_MS) {
        alignmentMode = false;
        failCounter = 0;
        int novySkok = ldrValue - ldrBaseline;
        laserDelta = (novySkok >= MIN_LASER_SKOK) ? novySkok : refDelta;
        lastKnownLaserDelta = laserDelta;
        ldrExpected = ldrValue;
        casPosledniAdaptace = ted;
        casPreruseni = 0;
        casNavratu = 0;
        laserStav = LASER_STAV_SVITI;
        Log("Laser srovnan.");
      }
    } else {
      casNavratu = 0;
    }
    return;
  }

  // --- PRIORITA 3: COOLDOWN ---
  if (isCoolingDown) {
    if (ted - cooldownTimer >= COOLDOWN) {
      isCoolingDown = false;
      if (laserEnabled || pracovniMod) {
        zahajZapnutiLaseru(ted);
      }
    }
    return;
  }

  // --- STAVOVÝ AUTOMAT ZAPÍNÁNÍ / ZHASÍNÁNÍ ---
  if (laserStav == LASER_STAV_NABEH || laserStav == LASER_STAV_STABILIZACE || laserStav == LASER_STAV_ZHASINA) {
    obsluzStavLaseru(ted);
    return;
  }

  // --- NORMÁLNÍ PROVOZ ---
  if (laserIsOn && laserStav == LASER_STAV_SVITI) {
    if (ted - laserOnTime > SENSOR_STABILIZE) {
      int minPokles = max(MIN_POKLES_PRERUSENI, (laserDelta * PRERUSENI_PROCENT) / 100);
      int prahPreruseni = ldrExpected - minPokles;
      if (prahPreruseni < 1) prahPreruseni = 1;

      if (ldrValue <= prahPreruseni) {
        // Při podezření na přerušení adaptaci zmrazíme a čekáme na potvrzení
        if (casPreruseni == 0) casPreruseni = ted;
        if (ted - casPreruseni >= DOBA_PRERUSENI_MS) {
          if (!pracovniMod && !ignoreLaserDet) {
            triggerAlarm();
          }
          casPreruseni = 0;
        }
      } else {
        casPreruseni = 0;
        // Průběžná adaptace na pomalé změny světla v místnosti při svítícím laseru
        if (ted - casPosledniAdaptace >= ADAPT_INTERVAL_MS) {
          casPosledniAdaptace = ted;
          if (ldrValue > ldrExpected) {
            int krok = (ldrValue - ldrExpected) / 4;
            if (krok < 1) krok = 1;
            ldrExpected += krok;
          } else if (ldrValue < ldrExpected) {
            int minExpected = max(MIN_LASER_SKOK, laserDelta);
            if (ldrExpected > minExpected) {
              int krok = (ldrExpected - ldrValue) / 8;
              if (krok < 1) krok = 1;
              ldrExpected -= krok;
              if (ldrExpected < minExpected) ldrExpected = minExpected;
            }
          }
        }
      }
    }
  } else if (laserEnabled || pracovniMod) {
    if (!isCoolingDown && !alignmentMode && !buttonsPressed && laserStav == LASER_STAV_VYPNUTY) {
      zahajZapnutiLaseru(ted);
    }
  }
}

void requestEvent() {
  if (i2c_req == 0x99) {
    Wire.write((const byte*)&myTelemetry, sizeof(DiagLaser)); 
    i2c_req = 0;
  } else if (i2c_req == 0x98) {
    Wire.write((const byte*)lastLog, 30);
    i2c_req = 0;
  } else if (i2c_req == 'S') {
    Wire.write((const uint8_t*)safeLebkaStatus, strlen((char*)safeLebkaStatus));
    i2c_req = 0;
  } else if (i2c_req == 'D') {
    Wire.write((const uint8_t*)safeLebkaData, strlen((char*)safeLebkaData));
    i2c_req = 0;
  } else if (i2c_req == 'L') {
    Wire.write((const uint8_t*)safeLebkaLog, strlen((char*)safeLebkaLog));
    i2c_req = 0;
  } else {
    Wire.write(pracovniMod ? (byte)0 : i2cStatus);
  }
}

void receiveEvent(int howMany) {
  while (Wire.available()) {
    byte c = Wire.read();
    if (c == 0x99 || c == 0x98 || c == 'S' || c == 'D' || c == 'L') {
      i2c_req = c;
    } else if (c == 'A') {
      // Jen přeposlat do Lebky. Master po 'A' nic nečte, proto se zde NESMÍ nastavit i2c_req -
      // jinak by následující běžný 30ms dotaz na stav laseru dostal místo stavu text "OK".
      pushBridgeCmd('A');
    } else if (c == '0') {
      targetPracovniMod = false;
      pushBridgeCmd('0');
    } else if (c == '3') {
      targetPracovniMod = true;
      targetLaserEnabled = true;
      pushBridgeCmd('3');
    } else if (c == 'N') { // Zapnout laser (dveře otevřeny > 15s)
      targetLaserEnabled = true;
    } else if (c == 'F') { // Vypnout laser (dveře zavřeny)
      targetLaserEnabled = false;
    } else if (c == 'Y') { // Ignorovat přerušení laseru v herním módu
      ignoreLaserDet = true;
    } else if (c == 'Z') { // Detekovat přerušení laseru v herním módu (výchozí)
      ignoreLaserDet = false;
    }
  }
}

void checkStatusPrint() {
  if (i2cStatus != lastStatusPrint) {
    char msg[25];
    sprintf(msg, "Zmena I2C stavu: %d", i2cStatus);
    Log(msg);
    lastStatusPrint = i2cStatus;
  }
}

int prectiLdrPrumer(uint8_t pocetVzorku) {
  analogRead(PIN_LDR); // Odhození prvního čtení kvůli přepnutí ADC kanálu
  long suma = 0;
  for (uint8_t i = 0; i < pocetVzorku; i++) {
    suma += analogRead(PIN_LDR);
  }
  return (int)(suma / pocetVzorku);
}

void triggerAlarm() {
  if (pracovniMod || ignoreLaserDet) return; // V pracovním/ignorovacím módu nikdy nespouštět alarm
  Log("PRERUSENO! Poplach.");
  i2cStatus = 1;      
  i2cTimer = millis(); 
  digitalWrite(PIN_LASER, LOW);
  laserIsOn = false;
  laserStav = LASER_STAV_VYPNUTY;
  casPreruseni = 0;
  isCoolingDown = true;
  cooldownTimer = millis();
}

void zahajZapnutiLaseru(unsigned long ted) {
  if (!laserEnabled && !pracovniMod) return;
  if (laserStav == LASER_STAV_NABEH || laserStav == LASER_STAV_STABILIZACE || laserStav == LASER_STAV_SVITI) return;

  digitalWrite(PIN_LASER, LOW);
  laserIsOn = false;
  casPreruseni = 0;
  casNavratu = 0;
  laserStav = LASER_STAV_NABEH;
  efektKrok = 0;
  efektJas = 0;
  efektCas = ted;
}

void zahajZhasnutiLaseru(unsigned long ted) {
  laserIsOn = false;
  casPreruseni = 0;
  casNavratu = 0;
  if (laserStav == LASER_STAV_VYPNUTY || laserStav == LASER_STAV_ZHASINA) return;

  if (laserStav == LASER_STAV_SVITI || laserStav == LASER_STAV_STABILIZACE || laserStav == LASER_STAV_ALIGNMENT) {
    efektJas = 255;
  } else if (efektJas <= 0) {
    digitalWrite(PIN_LASER, LOW);
    laserStav = LASER_STAV_VYPNUTY;
    return;
  }
  laserStav = LASER_STAV_ZHASINA;
  efektCas = ted;
}

void obsluzStavLaseru(unsigned long ted) {
  switch (laserStav) {
    case LASER_STAV_NABEH:
      switch (efektKrok) {
        case 0:
          // Krátká pauza před rozsvícením pro čisté změření okolního světla bez laseru
          if (ted - efektCas >= 30) {
            ldrBaseline = prectiLdrPrumer(4);
            analogWrite(PIN_LASER, 60);
            efektJas = 60;
            efektKrok = 1;
            efektCas = ted;
          }
          break;
        case 1:
          if (ted - efektCas >= 20) {
            analogWrite(PIN_LASER, 0);
            efektJas = 0;
            efektKrok = 2;
            efektCas = ted;
          }
          break;
        case 2:
          if (ted - efektCas >= 10) {
            analogWrite(PIN_LASER, 60);
            efektJas = 60;
            efektKrok = 3;
            efektCas = ted;
          }
          break;
        case 3:
          if (ted - efektCas >= 20) {
            analogWrite(PIN_LASER, 0);
            efektJas = 0;
            efektKrok = 4;
            efektCas = ted;
          }
          break;
        case 4:
          if (ted - efektCas >= 10) {
            efektJas = 0;
            efektKrok = 5;
            efektCas = ted;
          }
          break;
        case 5:
          if (ted - efektCas >= 5) {
            efektCas = ted;
            efektJas += 25;
            if (efektJas >= 255) {
              efektJas = 255;
              digitalWrite(PIN_LASER, HIGH);
              laserOnTime = ted;
              laserStav = LASER_STAV_STABILIZACE;
            } else {
              analogWrite(PIN_LASER, efektJas);
            }
          }
          break;
      }
      break;

    case LASER_STAV_STABILIZACE:
      // Po ustálení vyhodnotíme souběžný nárůst LDR oproti stavu těsně před zapnutím
      if (ted - laserOnTime >= SENSOR_STABILIZE) {
        int ldrPoZapnuti = prectiLdrPrumer(4);
        int skok = ldrPoZapnuti - ldrBaseline;
        bool korelaceOk = (skok >= MIN_LASER_SKOK);

        if (korelaceOk || pracovniMod || ignoreLaserDet) {
          failCounter = 0;
          laserIsOn = true;
          laserDelta = (skok >= MIN_LASER_SKOK) ? skok : lastKnownLaserDelta;
          if (skok >= MIN_LASER_SKOK) {
            lastKnownLaserDelta = skok;
          }
          ldrExpected = ldrPoZapnuti;
          casPosledniAdaptace = ted;
          casPreruseni = 0;
          laserStav = LASER_STAV_SVITI;
        } else {
          failCounter++;
          Log("Chyba trefeni pri zapnuti!");

          if (failCounter >= MAX_FAILURES) {
            digitalWrite(PIN_LASER, HIGH);
            laserIsOn = true;
            alignmentMode = true;
            laserStav = LASER_STAV_ALIGNMENT;
            casPosledniAdaptace = ted;
            casNavratu = 0;
            Log("Alignment mode aktivni.");
          } else {
            // Při startu nespouštíme okamžitý alarm do systému, pouze počkáme na další pokus/stabilizaci
            digitalWrite(PIN_LASER, LOW);
            laserIsOn = false;
            laserStav = LASER_STAV_VYPNUTY;
            isCoolingDown = true;
            cooldownTimer = ted;
          }
        }
      }
      break;

    case LASER_STAV_ZHASINA:
      if (ted - efektCas >= 5) {
        efektCas = ted;
        efektJas -= 15;
        if (efektJas <= 0) {
          efektJas = 0;
          digitalWrite(PIN_LASER, LOW);
          laserStav = LASER_STAV_VYPNUTY;
        } else {
          analogWrite(PIN_LASER, efektJas);
        }
      }
      break;

    default:
      break;
  }
}

void Log(const char* txt) {
  strncpy(lastLog, txt, 29);
  lastLog[29] = '\0';
  Serial.println(txt);
}