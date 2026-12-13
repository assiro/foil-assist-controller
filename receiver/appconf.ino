// appconf.ino - app_configuration del VESC: dump grezzo e patch di singoli byte
// Protocollo VESC: COMM_GET_APPCONF = 17, COMM_SET_APPCONF = 16.
// Nessun file su LittleFS: si legge la struttura dal VESC, si cambia un byte,
// si rispedisce indietro. La struttura e' quella del VESC, quindi il layout
// e' sempre coerente con il firmware in uso.
//
// NOTA: il protocollo non ha un comando per scrivere un singolo campo:
// SET_APPCONF invia sempre l'intera struttura. Quello che evitiamo e' il
// file .bin da generare e mantenere, non il transito della struttura.

#define COMM_GET_APPCONF 17
#define COMM_SET_APPCONF 16
#define APPCONF_MAX_LEN  1024

// Offset di ppm_control_type dentro app_configuration, ricavato il 02/12/2026
// con un hex-diff tra due dump identici tranne il tipo di controllo:
// duty=5, current=2 -> UNICA differenza al byte 34. Un solo byte, nessun dubbio.
#define APPCONF_OFS_PPM_CTRL_TYPE 34
#define PPM_CURRENT_NOREV 2
#define PPM_DUTY_NOREV    5

static uint8_t appconfBuf[APPCONF_MAX_LEN];
static int     appconfLen = 0;
static uint8_t appconfBackup[APPCONF_MAX_LEN];
static int     appconfBackupLen = 0;

int  appconfLength() { return appconfLen; }
const uint8_t *appconfRawPtr() { return appconfBuf; }

// Legge la app_configuration dal VESC. Ritorna i byte della struttura, 0 se fallisce.
int readVescAppconf() {
  McconfGuard configGuard;
  if (!configGuard.ownsLock()) return 0;
  VescUartGuard uartGuard(pdMS_TO_TICKS(2000));
  if (!uartGuard.ownsLock()) return 0;

  while (Serial2.available()) Serial2.read();

  uint8_t payload[1] = { COMM_GET_APPCONF };
  uint16_t crc = crc16_vesc(payload, 1);
  uint8_t pkt[6];
  pkt[0] = 0x02;
  pkt[1] = 1;
  pkt[2] = payload[0];
  pkt[3] = (crc >> 8) & 0xFF;
  pkt[4] = crc & 0xFF;
  pkt[5] = 0x03;
  Serial2.write(pkt, sizeof(pkt));
  Serial2.flush();

  uint8_t rx[1300];
  int rxLen = 0;
  unsigned long t0 = millis();
  while (millis() - t0 < 3000) {
    while (Serial2.available() && rxLen < (int)sizeof(rx)) rx[rxLen++] = Serial2.read();
    if (rxLen > 6 && rx[rxLen - 1] == 0x03) break;
    delay(1);
  }

  if (rxLen < 8 || rx[0] != 0x03) {
    DBG("APPCONF: risposta non valida (rx=%d)\n", rxLen);
    return 0;
  }

  int payloadLen = ((int)rx[1] << 8) | rx[2];
  int cfgLen = payloadLen - 1;   // -1: echo del comando
  if (cfgLen <= 0 || cfgLen > APPCONF_MAX_LEN || rxLen < 4 + cfgLen + 3) {
    DBG("APPCONF: lunghezza incoerente (payload=%d cfg=%d rx=%d)\n", payloadLen, cfgLen, rxLen);
    return 0;
  }

  memcpy(appconfBuf, rx + 4, cfgLen);
  appconfLen = cfgLen;
  DBG("APPCONF: letti %d byte\n", appconfLen);
  return appconfLen;
}

static bool writeAppconfRaw(const uint8_t *cfg, int cfgLen) {
  if (cfgLen <= 0 || cfgLen > 900) return false;

  static uint8_t tx[APPCONF_MAX_LEN + 16];
  int payloadLen = cfgLen + 1;
  tx[0] = 0x03;
  tx[1] = (payloadLen >> 8) & 0xFF;
  tx[2] = payloadLen & 0xFF;
  tx[3] = COMM_SET_APPCONF;
  memcpy(&tx[4], cfg, cfgLen);
  uint16_t crc = crc16_vesc(&tx[3], payloadLen);
  tx[4 + cfgLen] = (crc >> 8) & 0xFF;
  tx[5 + cfgLen] = crc & 0xFF;
  tx[6 + cfgLen] = 0x03;
  int pktLen = payloadLen + 6;

  VescUartGuard uartGuard(pdMS_TO_TICKS(2000));
  if (!uartGuard.ownsLock()) return false;
  while (Serial2.available()) Serial2.read();

  DBG("APPCONF: invio SET %d byte (cfg=%d)\n", pktLen, cfgLen);
  Serial2.write(tx, pktLen);
  Serial2.flush();

  // Risposta: pacchetto corto con ACK (0x01) o NACK (0x02). Su alcune config
  // il VESC non risponde e si riconnette: in quel caso si accetta il silenzio
  // e la verifica la fa il read-back chiamante.
  uint8_t rx[32];
  int rxLen = 0;
  unsigned long t0 = millis();
  while (millis() - t0 < 3000) {
    while (Serial2.available() && rxLen < (int)sizeof(rx)) rx[rxLen++] = Serial2.read();
    if (rxLen >= 3 && rx[rxLen - 1] == 0x03) break;
    delay(1);
  }
  // Il pacchetto di risposta comincia con 0x02 (tipo short packet): non e' un NACK.
  // Il NACK vero e' il payload: [0x02][len][0x02][crc][0x03].
  if (rxLen >= 3 && rx[0] == 0x02 && rx[2] == 0x02) {
    DBGLN("APPCONF: NACK dal VESC");
    return false;
  }
  DBG("APPCONF: risposta %d byte\n", rxLen);
  return true;
}

// Cambia un singolo byte: read -> patch -> SET -> read-back di verifica.
bool setAppconfByte(int offset, uint8_t value, String &err) {
  if (!isVescFirmware606()) { err = "VESC firmware diverso da 6.06"; return false; }
  if (readVescAppconf() <= 0) { err = "lettura appconf fallita"; return false; }
  if (offset < 0 || offset >= appconfLen) { err = "offset fuori range (len=" + String(appconfLen) + ")"; return false; }

  memcpy(appconfBackup, appconfBuf, appconfLen);
  appconfBackupLen = appconfLen;

  static uint8_t patched[APPCONF_MAX_LEN];
  memcpy(patched, appconfBuf, appconfLen);
  patched[offset] = value;

  if (!writeAppconfRaw(patched, appconfLen)) { err = "SET rifiutato (NACK)"; return false; }

  // Il VESC applica la appconf e si riavvia: non risponde subito. Si attende
  // che torni (max ~6s) prima di dichiarare fallito il read-back.
  bool back = false;
  for (int i = 0; i < 15 && !back; i++) {
    delay(400);
    if (readVescAppconf() > 0) back = true;
  }
  if (!back) { err = "scritto ma VESC non risponde (verifica dopo il riavvio)"; return false; }
  if (appconfBuf[offset] != value) {
    err = "read-back " + String((unsigned)appconfBuf[offset]) + " != " + String((unsigned)value);
    return false;
  }

  int diffs = 0;
  for (int i = 0; i < appconfLen; i++) if (appconfBuf[i] != appconfBackup[i]) diffs++;
  DBG("APPCONF: offset %d = %u, byte diversi dal backup: %d\n", offset, (unsigned)value, diffs);
  return true;
}

bool restoreAppconf(String &err) {
  if (appconfBackupLen <= 0) { err = "nessun backup in RAM"; return false; }
  if (!isVescFirmware606()) { err = "VESC firmware diverso da 6.06"; return false; }
  if (!writeAppconfRaw(appconfBackup, appconfBackupLen)) { err = "restore rifiutato"; return false; }
  return true;
}

// ===== PPM control type: cache + API minima =====
static int ppmTypeCache = -1;

int ppmTypeCurrent() { return ppmTypeCache; }

// Lettura fresca dal VESC: la cache NON va usata per la GET della pagina,
// altrimenti un cambio fatto da VESC Tool resta invisibile.
int ppmTypeReadFresh() {
  if (readVescAppconf() <= APPCONF_OFS_PPM_CTRL_TYPE) return -1;
  ppmTypeCache = appconfBuf[APPCONF_OFS_PPM_CTRL_TYPE];
  return ppmTypeCache;
}

void ppmTypeRefresh() {
  if (readVescAppconf() > APPCONF_OFS_PPM_CTRL_TYPE) {
    ppmTypeCache = appconfBuf[APPCONF_OFS_PPM_CTRL_TYPE];
    DBG("PPM: control type = %d\n", ppmTypeCache);
  }
}

bool setPpmCtrlType(uint8_t t) {
  ppmLastErr = "";
  if (t != PPM_CURRENT_NOREV && t != PPM_DUTY_NOREV) { ppmLastErr = "valore non ammesso"; return false; }
  String err;
  if (!setAppconfByte(APPCONF_OFS_PPM_CTRL_TYPE, t, err)) {
    ppmLastErr = err;
    DBG("PPM: set fallito: %s\n", err.c_str());
    return false;
  }
  ppmTypeCache = t;
  return true;
}
