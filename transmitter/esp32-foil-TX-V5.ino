/*
    TecnoFly remote controller for Foil Assist system
    2026 writed by Roberto Assiro and Lorenzo Assiro with the great contribution of UccioBot
    
    This program is free software under the terms of the GNU General Public License 
    as published by the Free Software Foundation.
    VERSION 5.xx - 2026 - EPAPER DISPLAY version GDEH0154D67 200x200, SSD1681
    ESP32 Core 3.5.5 + FreeRTOS
*/
#include <WiFi.h>
#include <esp_wifi.h>
#include <esp_now.h>
#include <FS.h>
#include <SPI.h>
#include <Wire.h>
#include <Adafruit_GFX.h>
#include <ArduinoOTA.h>
#include <EEPROM.h>
#include <ESP32httpUpdate.h>
#include <Update.h>
#include <AsyncTCP.h>
#include <HTTPClient.h>
#include "image.h"
#define ENABLE_GxEPD2_GFX 1
#include <GxEPD2_BW.h>
#include <Adafruit_NeoPixel.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/semphr.h>

// BLE fascia cardiaca: 0 = compilato fuori (sta nella partizione standard 1.28 MB)
// 1 = abilita cardio.ino (richiede partition scheme da 1.9 MB)
#define ENABLE_CARDIO 0
#if ENABLE_CARDIO
#include <NimBLEDevice.h>
#endif

# define LED  2
# define CHARGING 3
# define VIBRATOR  8
# define hallPin  0

#define WS_LED_PIN 10            // patch to turn off led ws2812 on esp32 c3 zero
#define WS_LED_COUNT 1
Adafruit_NeoPixel wsLED(WS_LED_COUNT, WS_LED_PIN, NEO_GRB + NEO_KHZ800);

// 1.54'' EPD Module
GxEPD2_BW<GxEPD2_154_D67, GxEPD2_154_D67::HEIGHT> 
display(GxEPD2_154_D67(/*CS=*/ 7, /*DC=*/ 1, /*RES=*/ 9, /*BUSY=*/ 10)); // GDEH0154D67 200x200, SSD1681

String VERSION = "5.57";   // 25/11/2026: elica rpm+inversione (via preset CW/CCW)
const char* ssidService     = "tecnofly";
const char* passwordService = "tecnofly";

String upgradeServer = "http://www.eoloonline.it/firmware/";
String upgradeFile = "efoilAssistController5.bin"; 
#define EEPROM_SIZE 32
bool espState = false;   
bool firstConnection = false;

uint displayMode; // display view mode
bool espStatus = false;

unsigned long lastRxTime = 0;   // fix 18/08/2026: istante ultimo pacchetto RX (per vincolo trust)

unsigned long lastTime;  
const unsigned long transmissionInterval = 100;  // send throttle to receiver in ms
const unsigned long displayUpdateInterval = 800; // update epaper display every xxx ms
unsigned long vibrationTimeOff;
unsigned long vibrationTime = 0; 
unsigned long timerOff = 0; 
unsigned long timerNoConnect = 0; 
unsigned long sleepTicks = 0;      // auto-sleep: tick da 100 ms (espnowTask)

int hallValue;
int throttle;

int counter;
bool lowBatt = false;
bool lowBattFlag = false;      // allarme batteria deciso dalla RX (fix 13/10/2026)
bool lock = true;
bool unlockHolding = false;                // trigger premuto per la procedura di unlock
bool unlockArmed = false;                  // pressione lunga completata, in attesa di rilascio
unsigned long unlockHoldStart = 0;         // istante di inizio pressione trigger
const unsigned long UNLOCK_HOLD_MS = 1800; // pressione lunga (ms) per armare lo sblocco
uint valMin = 1600;
uint valMax = 2600;
uint valMiddle = ((valMax - valMin) / 2) + valMin;

uint16_t trustWatts = 2200;              // watt VESC (1500-2200) — SOLO RAM (fix 20/08/2026: fonte di verità = VESC/RX, niente EEPROM sul controller)
bool trustSynced = false;                // fix 20/08/2026: true solo dopo sync col valore reale della board
//uint8_t  maxPower;                          // percentuale derivata da trustWatts per throttle cap
volatile bool trustMenuActive = false;      // fix 06/09/2026: true mentre si regola il trust nel menu
volatile uint32_t trustMenuExitTime = 0;   // fix 06/09/2026: istante uscita menu trust (settle 5s prima di riprendere sync RX)

uint16_t propRpm = 0;   // rpm MECCANICI elica (0 = non impostato) - inviati alla RX
bool propInvert = false;     // true = rotazione invertita (m_invert_direction = 1)
// Config motore selezionabile dal menu: 0 = BLDC (mcconf.bin), 1 = FOC (focconf.bin).
// Valori "coded" nel pacchetto per non reagire a padding di firmware vecchi.
volatile uint8_t motorCfgSel = 0;
volatile bool motorMenuActive = false;
volatile bool propMenuActive = false;
uint8_t ppmTypeNow = 0;
uint8_t ppmReqSent = 0;   // true mentre si regola l'elica: blocca la sync
// true solo dopo aver letto lo stato reale dalla RX: prima di allora il
// controller NON annuncia nessuna selezione, cosi' un controller nuovo o
// appena acceso non puo' sovrascrivere la configurazione della ricevente.
volatile bool motorCfgSynced = false;
#define MOTORCFG_BLDC 0xA0
#define MOTORCFG_FOC  0xA1
// BLE fascia cardiaca (definite qui: usate da main, display e cardio.ino)
volatile uint8_t heartRate = 0;
volatile bool    hrValid   = false;
struct TxPkt { int throttle; uint16_t trustWatts; uint16_t propRpm; uint8_t propInvert; uint8_t heartRate; uint8_t hrValid; uint8_t motorCfg; uint8_t ppmReq; };  // ESP-NOW TX->RX (12 B: i due campi HR stanno nel padding)  // ESP-NOW: throttle (4B) + trustWatts (2B)
uint8_t surfingSeconds;  // timer for seconds in surfing mode (throttle off)
uint16_t surfingMinutes;

// data from vesc
struct vescValues {
        float voltage;  
        float tempMosfet;
        float current;
        int power;
};

struct vescValues data;

float inpVoltage;  
float tempMosfet;
float avgInputCurrent;
float watt;
int batpercentage;
int file;
uint powerCounter;
uint powerAverage;
uint powerIndex;
float receiverVersion;
char message1[9];
char message2[9];
char message3[9];  
int Tminutes;
int Tseconds;
int Mminutes;
int Mseconds;  
uint takeOff;
uint wave;
uint waveBestTime;
uint rideNumber;
int score;                    // rider score dalla RX (fix 20/08/2026)
bool gravityAlarm;
bool riderAlert;
bool pumping = false;
bool boardMoving = false;   // aggiornato da OnDataRecv
bool vibrationAlarm = false;
bool justOneAlert;
uint record;
bool recordAlertActive = false;   // mostra schermata record sul display
unsigned long recordAlertTimer = 0;  // fino a quando

uint boardCode;
uint8_t broadcastAddress[6] = {0x4C, 0x11, 0xAE, 0x0D, 0xE5, 0x35};//RECEIVER MAC ADDRESS
esp_now_peer_info_t peerInfo;

// Must match the receiver structure// Structure example to send data
typedef struct struct_message {
        float a;
        float tempMosfet;  
        float avgInputCurrent;  
        int watt;
        int batt;
        int file;
        uint powerCounter;
        uint powerAverage;
        uint powerIndex;
        float receiverVersion;
        char message1[9];
        char message2[9];
        char message3[9];  
        int Tminutes;
        int Tseconds;   
        int Mminutes;
        int Mseconds;  
        uint takeOff;
        uint wave;
        uint waveBestTime;
        uint rideNumber;
        bool gravityAlarm;
        bool riderAlert = false;
        bool pumping = false;
        bool boardMoving = false;   // dalla RX: tavola in movimento (rms > soglia)
        uint record;
        uint16_t trustWatts;   // dalla RX: l_watt_max reale del VESC (sync trust, fix 20/08/2026)
        int score;             // dalla RX: rider score (fix 20/08/2026) — VIEW 1 dati
        bool lowBattFlag;      // dalla RX: allarme batteria (fix 13/10/2026)
        uint8_t motorCfg;      // dalla RX: config motore attiva (MOTORCFG_BLDC / MOTORCFG_FOC)
        uint16_t propRpm;      // dalla RX: rpm elica reali nel VESC
        uint8_t propInv;       // dalla RX: 1 = rotazione invertita
        uint8_t ppmType;       // dalla RX: PPM control type (2=current, 5=duty)
        //float watthour;
} struct_message;

struct myData {int a;};

// Create a struct_message called myData
struct_message myData;
struct_message incomingReadings;

// ================== MUTEX & DATA ==================
SemaphoreHandle_t dataMutex;
struct TxData {
    uint16_t trigger;
    uint8_t status;
    uint32_t counter;
};

TxData txData;

// Callback when data is sent
void OnDataSent(const esp_now_send_info_t *info, esp_now_send_status_t status) {  
  if (status == 0){
        espStatus = true;
  }else{
        espStatus = false;
  }
}

void OnDataRecv(const esp_now_recv_info_t *info, const uint8_t *incomingData, int len){    
        // Reject malformed frames and packets from a device other than the paired receiver.
        if (info == nullptr || incomingData == nullptr || len != (int)sizeof(incomingReadings) ||
            memcmp(info->src_addr, broadcastAddress, sizeof(broadcastAddress)) != 0) {
                return;
        }
        memcpy(&incomingReadings, incomingData, sizeof(incomingReadings));
        inpVoltage = incomingReadings.a;
        tempMosfet = incomingReadings.tempMosfet;
        avgInputCurrent = incomingReadings.avgInputCurrent;
        watt = incomingReadings.watt;
        batpercentage = incomingReadings.batt;
        file = incomingReadings.file+1;    
        powerCounter = incomingReadings.powerCounter;
        powerAverage = incomingReadings.powerAverage;
        powerIndex = incomingReadings.powerIndex;
        receiverVersion = incomingReadings.receiverVersion;
        Tminutes = incomingReadings.Tminutes;
        Tseconds = incomingReadings.Tseconds;      
        Mminutes = incomingReadings.Mminutes;
        Mseconds = incomingReadings.Mseconds;    
        wave = incomingReadings.wave;
        takeOff = incomingReadings.takeOff;
        waveBestTime = incomingReadings.waveBestTime;    
        gravityAlarm = incomingReadings.gravityAlarm;  
        riderAlert = incomingReadings.riderAlert;   
        pumping = incomingReadings.pumping;
        boardMoving = incomingReadings.boardMoving;   
        record = incomingReadings.record;     
        score = incomingReadings.score;
        lowBattFlag = incomingReadings.lowBattFlag;   // allarme batteria dalla RX (fix 13/10/2026)      // rider score (fix 20/08/2026)
        // Sync trust dalla board (fix 20/08/2026): il controller adotta l_watt_max reale
        // del VESC. NIENTE EEPROM: la fonte di verità è il VESC (mcconf.bin sulla RX),
        // sul controller il valore vive solo in RAM.
        if (!trustMenuActive && (millis() - trustMenuExitTime > 5000) && incomingReadings.trustWatts >= 1500 && incomingReadings.trustWatts <= 2200) {
            trustWatts = incomingReadings.trustWatts;
            trustSynced = true;
        }
        // Sync config motore dalla board: il menu mostra sempre il file davvero attivo
        // nella ricevente (0 = mcconf.bin, 1 = focconf.bin). Ignorato durante la selezione.
        if (!motorMenuActive && (incomingReadings.motorCfg == MOTORCFG_BLDC || incomingReadings.motorCfg == MOTORCFG_FOC)) {
            motorCfgSel = (incomingReadings.motorCfg == MOTORCFG_FOC) ? 1 : 0;
            motorCfgSynced = true;   // da ora il controller conosce lo stato reale
        }
        // Sync elica dalla board: rpm e inversione reali del VESC. NIENTE EEPROM:
        // la fonte di verita' e' il VESC, sul controller il valore vive solo in RAM.
        if (incomingReadings.ppmType == 2 || incomingReadings.ppmType == 5) ppmTypeNow = incomingReadings.ppmType;
        if (!propMenuActive && incomingReadings.propRpm >= 2500 && incomingReadings.propRpm <= 4500) {
            propRpm = incomingReadings.propRpm;
            propInvert = (incomingReadings.propInv != 0);
        }
    //      waveBuffer[incomingReadings.rideNumber] = incomingReadings.wave;
    //      takeOffBuffer[incomingReadings.rideNumber] = incomingReadings.takeOff;
    //      waveBestTimeBuffer[incomingReadings.rideNumber] = incomingReadings.waveBestTime; 

        firstConnection = true;
        lastRxTime = millis();   // fix 18/08/2026: link attivo (usato da setTrustPower)
  //    if(incomingReadings.rideNumber != 0){Serial.println(incomingReadings.rideNumber);}
  //    Serial.println(receiverVersion);           
 //Serial.println(riderAlert);    
}

////  MODIFICA 
// ================== PROTOTYPES ==================
void espnowTask(void *pvParameters);
void logicTask(void *pvParameters);
void displayTask(void *pvParameters);
void displayTaskReal(void *pvParameters);
int stabilize_throttle(int raw);


void setup() {
    Serial.begin(115200); 
    WiFi.mode(WIFI_STA);    
    pinMode(WS_LED_PIN, INPUT);
    wsLED.begin();      // Abilita il controllo WS2812
    wsLED.clear();      // Imposta 0,0,0
    wsLED.show();       // ⚡ Spegne il LED in <1ms
    pinMode(LED, OUTPUT);
    pinMode(VIBRATOR, OUTPUT);
    pinMode(CHARGING, INPUT);
    digitalWrite(LED , 0);
    digitalWrite(VIBRATOR , 0);
    analogReadResolution(12);
    EEPROM.begin(EEPROM_SIZE);

    delay (200);    
    WiFi.setTxPower(WIFI_POWER_15dBm);
    //    esp_wifi_set_channel(1, WIFI_SECOND_CHAN_NONE);  // fixed channel (es. 1)
    //    esp_wifi_set_protocol(WIFI_IF_STA, WIFI_PROTOCOL_LR);  // enable long range

    display.init(); 
    macSetting();  
    // Init ESP-NOW
    if (esp_now_init() != 0) {
        Serial.println("Error ESP-NOW");
        return;
    }else{
        Serial.println("ESP-NOW OK!");
    }

    esp_now_register_send_cb(OnDataSent);
    esp_now_register_recv_cb(OnDataRecv);

    // Register peer
    memcpy(peerInfo.peer_addr, broadcastAddress, 6);
    peerInfo.channel = 0;  
    peerInfo.encrypt = false;
    
    // Add peer        
    if (esp_now_add_peer(&peerInfo) != ESP_OK){
        Serial.println("Failed to add peer");
        return;
    }

    // ---------- MUTEX ----------
    dataMutex = xSemaphoreCreateMutex();
    startingEpaperDisplay();
    firstInit();
#if ENABLE_CARDIO
    cardioBegin();   // BLE fascia cardiaca (task a bassa priorita')
#endif
    //hallTest();  // ONLY FOR TEST WITH USB CONNECTED 

     // ---------- TASKS ----------
    xTaskCreate(espnowTask, "ESPNow", 4096, NULL, 3, NULL);
    xTaskCreate(logicTask, "Logic", 4096, NULL, 2, NULL);
    xTaskCreate(displayTask, "Display", 8192, NULL,1, NULL);

}

void loop() {vTaskDelay(portMAX_DELAY);}

// ================== TASK ESP-NOW ==================
void espnowTask(void *pvParameters) {
    TickType_t lastWake = xTaskGetTickCount();
    for (;;) {
            read_throttle();
            if (throttle > 10) {
                        timerOff = 0;
                        timerNoConnect = 0;
                        sleepTicks = 0;   // trigger attivo: azzera contatore auto-sleep
                        if (lock) {
                              // Procedura di unlock: tieni premuto il trigger per UNLOCK_HOLD_MS,
                              // vibrazione quando il tempo è raggiunto, poi rilascia per sbloccare
                              if (!unlockHolding) { unlockHolding = true; unlockHoldStart = millis(); }
                              if ((millis() - unlockHoldStart >= UNLOCK_HOLD_MS) && !unlockArmed) {
                                    unlockArmed = true;
                                    vibrationTime = 300;   // "tempo raggiunto, rilascia il trigger"
                              }
                        }
            } else {
                        if (lock && unlockArmed) {
                              lock = false;             // sblocco completato
                              vibrationTime = 800;      // conferma sblocco
 //                             showGo();
                        }
                        unlockHolding = false;          // trigger rilasciato: azzera la procedura
                        unlockArmed = false;
                        timerOff++;
                        // AUTO-SLEEP: tavola in movimento (boardMoving dalla RX) = resta sveglio
                        if (boardMoving) { sleepTicks = 0; } else { sleepTicks++; }
                        surfingSeconds = (timerOff / 10) / 60;
                        surfingMinutes = (timerOff / 10) % 60;
            }
            int throttleToSend = throttle;
            if (lock) { throttleToSend = 0; }  
            // SMOOTH fisso (fix 18/08/2026): filtro asimmetrico sempre attivo,
            // rimosse le curve selezionabili (LINEAR/STRONG/SOFT) dal menu
            throttleToSend = stabilize_throttle(throttleToSend);
            // Fix 20/08/2026: prima del primo sync con la board invia 0 (la RX lo ignora),
            // così il controller non sovrascrive il valore reale del VESC.
            // Dopo il sync invia il valore adottato (identico a quello della board -> nessuna riscrittura).
            // Niente EEPROM: il trust vive solo in RAM (fonte di verità = VESC/RX).

            TxPkt pkt = { throttleToSend, trustSynced ? trustWatts : 0, propRpm, propInvert ? 1 : 0, heartRate, hrValid ? 1 : 0, motorCfgSynced ? (motorCfgSel ? MOTORCFG_FOC : MOTORCFG_BLDC) : 0 , ppmReqSent};   // config motore solo dopo il sync
            esp_now_send(broadcastAddress, (uint8_t *)&pkt, sizeof(pkt));
            vTaskDelayUntil(&lastWake, pdMS_TO_TICKS(transmissionInterval));
        }
}

// ================== TASK LOGIC ==================
void logicTask(void *pvParameters) {
    for (;;) {
        if (xSemaphoreTake(dataMutex, portMAX_DELAY)) {
                if(lowBatt){
                    digitalWrite(LED , 1);
                }else{
                    digitalWrite(LED , 0);
                }
                if(gravityAlarm){
                        if(!lock){
                            throttle = 0;
                            lock = 1;                    
                            vibration_confirm(800);
                        }
                }

                if(riderAlert){
                    vibrationTime = 1500;           // vibrazione lungo in tutti i modi
                    if(!recordAlertActive){
                        recordAlertActive = true;   // mostra schermata record
                        recordAlertTimer = millis() + 5000;  // per 5 secondi
                    }
                }

                // Autoscadenza schermata record
                if(recordAlertActive && millis() > recordAlertTimer){
                    recordAlertActive = false;
                }

                vibration();
                checkCharging();

                txData.status = 1;
                txData.counter++;
                xSemaphoreGive(dataMutex);
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}

///////////////////////////////
//######## FUNCTIONS #########

void startingEpaperDisplay(){  
        display.setRotation(0);
        display.setFont(NULL); 
        display.setTextColor(GxEPD_BLACK);
        display.fillScreen(GxEPD_WHITE);     
        delay(500);
        display.setFullWindow();
//        display.setPartialWindow(0, 0, 200, 200); 
        display.nextPage();
        delay(2000);
        checkCharging();
        display.setPartialWindow(0, 0, 200, 200);
        display.firstPage();
        display.setTextSize(6); 
        display.setCursor(15, 5); 
        display.print("Tecno"); 
        display.setCursor(50, 55); 
        display.print("Fly"); 
        display.setTextSize(3);      
        display.setCursor(0,115);
        display.println("Foil Assist");
        display.setTextSize(2);
        display.setCursor(20,155);
        display.println("R. & L. Assiro");
        display.setCursor(5,180);
        display.print("Ver. ");
        display.print(VERSION);
        display.nextPage();
        delay(3000);
        digitalWrite(LED,1);
        displayBitmap(0, 0, TecnoFlyLogo, 200, 200);
        delay(2000);  
        digitalWrite(LED,0);

}

void vibration(){
          int timeOn = vibrationTime;
          if ((vibrationTimeOff + vibrationTime + timeOn < millis()) and (vibrationTime > 0)) {
                digitalWrite(VIBRATOR,1);
                vibrationTimeOff = millis();
          }else if(vibrationTimeOff + vibrationTime < millis()) {
                digitalWrite(VIBRATOR,0);
                vibrationTime = 0;
          }      
}

void vibration_confirm(int vibrationTime){
      digitalWrite(LED,1);
      digitalWrite(VIBRATOR,1);
      delay(vibrationTime);          
      digitalWrite(LED,0);
      digitalWrite(VIBRATOR,0);
}


void macSetting(){
        uint8_t currentMAC[6];
        WiFi.macAddress(currentMAC);
        Serial.println("");
//        Serial.print("MAC originale: ");
        for (int i = 0; i < 6; i++) {
                if (i > 0) Serial.print(":");
                Serial.printf("%02X", currentMAC[i]);
        }
        Serial.println();     
        uint8_t lsb = EEPROM.read(13);
        uint8_t msb = EEPROM.read(14);
        broadcastAddress[4] = msb;  // aggiorna il terzo byte
        broadcastAddress[5] = lsb;  // aggiorna il quarto byte
        boardCode = (msb << 8) | lsb;
        Serial.print("EEPROM serial number: ");
        Serial.println(boardCode);  

        Serial.print("BROADCAST MAC ADDRESS: ");
        for (int i = 0; i < 6; i++) {
                if (i > 0) Serial.print(":");
                Serial.printf("%02X", broadcastAddress[i]);
        }
        Serial.println();
        uint8_t customMAC[6] = {0xA4, 0xCF, 0x12, 0xDC, msb, lsb};//TRANSMITTER MAC ADDRESS
        esp_err_t result = esp_wifi_set_mac(WIFI_IF_STA, customMAC);
        
        if (result == ESP_OK) {
//            Serial.println("MAC address cambiato con successo!");
            Serial.print("NEW MAC:  ");
            Serial.println(WiFi.macAddress());                
        } else {
//            Serial.print("Errore nel cambiare il MAC address. Codice errore: ");
            Serial.println(result);
        }
}

void checkCharging(){
      if (digitalRead(CHARGING) == HIGH) {
          do {
              displayBitmap(0, 0, chargerLogo, 200, 200); 
          } while (display.nextPage()); 
          delay(1000);                   
          display.hibernate();             
          esp_deep_sleep_start();       
      }
}

// Nota: la procedura di unlock ora è gestita direttamente in espnowTask
// (pressione lunga UNLOCK_HOLD_MS + rilascio, non bloccante).