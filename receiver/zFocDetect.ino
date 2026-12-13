// ======================================================
// zFocDetect.ino - MOTOR PARAMETERS AND GAINS
//
// Cosa fa, in due passi:
//   1) /focProbe  -> COMM_DETECT_MOTOR_R_L: misura R, L e ld-lq a motore fermo
//   2) /focCalc   -> inserito il flux, calcola kp/ki/observer gain, aggiorna il
//                    file selezionato (ponte) e lo programma nel VESC
//
// Le formule sono quelle del firmware (conf_general_calc_apply_foc_cc_kp_ki_gain):
//   bw = 1 / (tc * 1e-6)
//   kp = L * bw        ki = R * bw        gain = (1e-3 / flux^2) * 1e6
// Roberto ha scelto tc = 500 us, la stessa del tasto Calcola del VESC Tool.
// (La detection interna del VESC usa 1000 us: con 500 kp e ki sono il doppio.)
//
// La misura del flux linkage NON e' disponibile su questa build del VESC:
// i comandi 26 e 57 non vengono eseguiti. Il valore si inserisce a mano.
//
// Codifiche da non confondere:
//   - mc_configuration: float32_auto (bits IEEE, 4 byte, big-endian)
//   - argomenti e risposte dei comandi di detection: int32 scalati (valore * scala)
//   - il comando R/L risponde con L e ld-lq in MICROHENRY; in mcconf sono in H
//
// Questo file deve restare l'ULTIMO in ordine alfabetico: usa mcconfBuf,
// mcconfLen, saveMcconfToFile(), writeMcconfToVesc(), floatToBigEndian().
// ======================================================

#include <esp_system.h>
#include <esp_task_wdt.h>
#define COMM_DETECT_MOTOR_R_L      25
#define FOC_CFG_LEN 483
#define MCCONF_OFS_MOTOR_TYPE         6
#define MCCONF_OFS_FOC_CURRENT_KP     123
#define MCCONF_OFS_FOC_CURRENT_KI     127
#define MCCONF_OFS_FOC_MOTOR_L        157
#define MCCONF_OFS_FOC_MOTOR_LD_LQ    161
#define MCCONF_OFS_FOC_MOTOR_R        165
#define MCCONF_OFS_FOC_MOTOR_FLUX     169
#define MCCONF_OFS_FOC_OBSERVER_GAIN  173
#define MOTOR_TYPE_FOC_VALUE          2
#define FOC_TC_US                     500.0f

static uint8_t focRxPkt[640];
static char    focLastHex[61] = "";
static bool    focLogWritable = false;

// ======================= LOG SU FILE =======================

static void focLog(const char *fmt, ...) {
  File f = LittleFS.open("/foclog.txt", "a");
  if (!f) { focLogWritable = false; return; }
  focLogWritable = true;
  char buf[96];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  f.printf("%lu %s\n", (unsigned long)millis(), buf);
  f.close();
}

static void focLogReset() {
  File f = LittleFS.open("/foclog.txt", "w");
  if (!f) { focLogWritable = false; return; }
  focLogWritable = true;
  f.printf("--- run ---\n");
  f.close();
}

// Mostra la CODA del log: le righe nuove finiscono in fondo, e leggendo
// dall'inizio si vedeva sempre la prova precedente.
String focLogText() {
  File f = LittleFS.open("/foclog.txt", "r");
  if (!f) return String("(no log file)");
  size_t sz = f.size();
  size_t want = 1500;
  size_t start = (sz > want) ? (sz - want) : 0;
  if (start > 0) f.seek(start);
  String s = "";
  while (f.available()) s += (char)f.read();
  f.close();
  if (s.length() == 0) s = "(empty)";
  return s;
}

String focBootInfoJson() {
  esp_reset_reason_t rr = esp_reset_reason();
  const char *name = "unknown";
  switch (rr) {
    case ESP_RST_POWERON:   name = "power-on"; break;
    case ESP_RST_SW:        name = "software restart"; break;
    case ESP_RST_PANIC:     name = "exception/panic"; break;
    case ESP_RST_INT_WDT:   name = "interrupt watchdog"; break;
    case ESP_RST_TASK_WDT:  name = "task watchdog"; break;
    case ESP_RST_WDT:       name = "other watchdog"; break;
    case ESP_RST_BROWNOUT:  name = "brownout"; break;
    case ESP_RST_DEEPSLEEP: name = "deep sleep"; break;
    case ESP_RST_EXT:       name = "external reset"; break;
    default: break;
  }
  char j[300];
  snprintf(j, sizeof(j),
           "{\"reason\":%d,\"name\":\"%s\",\"free\":%u,\"minfree\":%u,\"uptime\":%lu,"
           "\"fsUsed\":%u,\"fsTotal\":%u}",
           (int)rr, name, (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMinFreeHeap(),
           (unsigned long)(millis() / 1000),
           (unsigned)LittleFS.usedBytes(), (unsigned)LittleFS.totalBytes());
  return String(j);
}

// ======================= CODIFICA VESC (int32 scalato) =======================

static void focPutScaledFloat(uint8_t *buf, int &idx, float value, float scale) {
  int32_t v = (int32_t)lroundf(value * scale);
  buf[idx++] = (uint8_t)((v >> 24) & 0xFF);
  buf[idx++] = (uint8_t)((v >> 16) & 0xFF);
  buf[idx++] = (uint8_t)((v >>  8) & 0xFF);
  buf[idx++] = (uint8_t)( v        & 0xFF);
}

static float focGetScaledFloat(const uint8_t *buf, int idx, float scale) {
  int32_t v = (int32_t)(((uint32_t)buf[idx] << 24) |
                        ((uint32_t)buf[idx + 1] << 16) |
                        ((uint32_t)buf[idx + 2] << 8) |
                         (uint32_t)buf[idx + 3]);
  return (float)v / scale;
}

// ======================= LETTURA PACCHETTO =======================

static int focReadPacket(uint8_t *payload, int maxLen, uint32_t timeoutMs) {
  uint32_t t0 = millis();
  int state = 0;
  int len = 0;
  int idx = 0;
  bool longPkt = false;

  while (millis() - t0 < timeoutMs) {
    if (!Serial2.available()) {
      esp_task_wdt_reset();
      delay(1);
      continue;
    }
    uint8_t b = Serial2.read();

    switch (state) {
      case 0:
        if (b == 0x02) { longPkt = false; state = 1; idx = 0; }
        else if (b == 0x03) { longPkt = true; state = 1; idx = 0; }
        break;
      case 1:
        if (longPkt) { len = (int)b << 8; state = 2; }
        else { len = b; state = 3; }
        break;
      case 2:
        len |= b;
        if (len <= 0 || len > maxLen) return -2;
        state = 3;
        break;
      case 3:
        payload[idx] = b;
        if (idx < 20) snprintf(focLastHex + idx * 3, 4, "%02X ", b);
        idx++;
        if (idx >= len) state = 4;
        break;
      case 4: state = 5; break;
      case 5: state = 6; break;
      default:
        if (b == 0x03) return idx;
        // Pacchetto disallineato: riparte dal byte corrente invece di abortire.
        if (b == 0x02 || b == 0x03) { longPkt = (b == 0x03); state = 1; }
        else { state = 0; }
        idx = 0;
        len = 0;
        break;
    }
  }
  return 0;
}

// Attesa della risposta al comando appena inviato.
static bool focWaitResponse(uint8_t expect, uint8_t *resp, int *rlen, uint32_t timeoutMs) {
  uint32_t t0 = millis();
  while (millis() - t0 < timeoutMs) {
    int len = focReadPacket(focRxPkt, sizeof(focRxPkt), 2000);
    if (len < 0) return false;
    if (len == 0) continue;
    if (focRxPkt[0] == expect) {
      if (rlen) *rlen = len;
      if (resp && len <= 32) memcpy(resp, focRxPkt, len);
      return true;
    }
    esp_task_wdt_reset();
    delay(1);
  }
  return false;
}

// Comandi senza argomenti: framing CORTO (0x02). Il VESC risponde a questo,
// non al framing lungo con un byte di payload.
static bool focExchangeShort(uint8_t cmd, uint8_t expect, uint8_t *resp,
                             int *rlen, uint32_t timeoutMs) {
  {
    uint32_t last = millis();
    while (millis() - last < 5) {
      if (Serial2.available()) { Serial2.read(); last = millis(); }
      else { esp_task_wdt_reset(); delay(1); }
    }
  }
  uint8_t payload[1] = { cmd };
  uint16_t crc = crc16_vesc(payload, 1);
  uint8_t pkt[6] = { 0x02, 1, cmd, (uint8_t)(crc >> 8), (uint8_t)(crc & 0xFF), 0x03 };
  Serial2.write(pkt, sizeof(pkt));
  Serial2.flush();
  return focWaitResponse(expect, resp, rlen, timeoutMs);
}

static void focSendShort(uint8_t cmd) {
  uint8_t payload[1] = { cmd };
  uint16_t crc = crc16_vesc(payload, 1);
  uint8_t pkt[6] = { 0x02, 1, cmd, (uint8_t)(crc >> 8), (uint8_t)(crc & 0xFF), 0x03 };
  Serial2.write(pkt, sizeof(pkt));
  Serial2.flush();
}

// Manda un comando con framing long e aspetta il payload che comincia con
// "expect". Aspetta prima che la linea sia ferma, per non tagliare a meta'
// una risposta precedente.
static bool focExchange(const uint8_t *pl, int plen, uint8_t expect,
                        uint8_t *resp, int *rlen, uint32_t timeoutMs) {
  uint8_t pkt[40];
  int k = 0;
  pkt[k++] = 0x03;
  pkt[k++] = (uint8_t)((plen >> 8) & 0xFF);
  pkt[k++] = (uint8_t)(plen & 0xFF);
  memcpy(&pkt[k], pl, plen); k += plen;
  uint16_t crc = crc16_vesc(pl, plen);
  pkt[k++] = (uint8_t)(crc >> 8);
  pkt[k++] = (uint8_t)(crc & 0xFF);
  pkt[k++] = 0x03;

  {
    uint32_t last = millis();
    while (millis() - last < 5) {
      if (Serial2.available()) { Serial2.read(); last = millis(); }
      else { esp_task_wdt_reset(); delay(1); }
    }
  }

  Serial2.write(pkt, k);
  Serial2.flush();

  uint32_t t0 = millis();
  while (millis() - t0 < timeoutMs) {
    int len = focReadPacket(focRxPkt, sizeof(focRxPkt), 2000);
    if (len < 0) return false;
    if (len == 0) continue;
    if (focRxPkt[0] == expect) {
      if (rlen) *rlen = len;
      if (resp && len <= 32) memcpy(resp, focRxPkt, len);
      return true;
    }
    esp_task_wdt_reset();
    delay(1);
  }
  return false;
}

// ======================= VALORI PRESENTI NEL VESC =======================

static bool focReadVescConfig(uint8_t *dst) {
  int rlen = 0;
  if (!focExchangeShort(COMM_GET_MCCONF, COMM_GET_MCCONF, NULL, &rlen, 5000)) return false;
  if (rlen < 1 + FOC_CFG_LEN) return false;
  memcpy(dst, focRxPkt + 1, FOC_CFG_LEN);
  return true;
}

String focValuesJson() {
  uint8_t cfg[FOC_CFG_LEN];

  VescUartGuard uartGuard(pdMS_TO_TICKS(3000));
  if (!uartGuard.ownsLock()) return String("{\"ok\":false,\"err\":\"uart busy\"}");
  if (!focReadVescConfig(cfg)) return String("{\"ok\":false}");

  float kp   = bigEndianToFloat(&cfg[MCCONF_OFS_FOC_CURRENT_KP]);
  float ki   = bigEndianToFloat(&cfg[MCCONF_OFS_FOC_CURRENT_KI]);
  float l    = bigEndianToFloat(&cfg[MCCONF_OFS_FOC_MOTOR_L]);
  float ldlq = bigEndianToFloat(&cfg[MCCONF_OFS_FOC_MOTOR_LD_LQ]);
  float r    = bigEndianToFloat(&cfg[MCCONF_OFS_FOC_MOTOR_R]);
  float flx  = bigEndianToFloat(&cfg[MCCONF_OFS_FOC_MOTOR_FLUX]);
  float gain = bigEndianToFloat(&cfg[MCCONF_OFS_FOC_OBSERVER_GAIN]);

  char j[256];
  snprintf(j, sizeof(j),
           "{\"ok\":true,\"r\":%.6f,\"l\":%.8f,\"ldlq\":%.8f,\"flux\":%.7f,"
           "\"kp\":%.6f,\"ki\":%.4f,\"gain\":%.1f}",
           r, l, ldlq, flx, kp, ki, gain);
  return String(j);
}

// ======================= MISURA R / L (motore fermo) =======================

String focProbeJson() {
  VescUartGuard uartGuard(pdMS_TO_TICKS(3000));
  if (!uartGuard.ownsLock()) return String("{\"ok\":false,\"err\":\"uart busy\"}");

  uint8_t resp[32];
  int rlen = 0;
  focLogReset();
  bool got = focExchangeShort(COMM_DETECT_MOTOR_R_L, COMM_DETECT_MOTOR_R_L, resp, &rlen, 20000);

  char j[320];
  if (!got || rlen < 13) {
    focLog("R/L: nessuna risposta (got=%d)", rlen);
    snprintf(j, sizeof(j),
             "{\"ok\":false,\"got\":%d,\"hex\":\"%s\"}", rlen, focLastHex);
    return String(j);
  }

  // Il VESC risponde con L e ld-lq in microhenry: qui si portano in henry,
  // come nella mcconf, cosi' la pagina ha una sola unita' per fonte.
  float r    = focGetScaledFloat(resp, 1, 1e6f);
  float l    = focGetScaledFloat(resp, 5, 1e3f) * 1e-6f;
  float ldlq = focGetScaledFloat(resp, 9, 1e3f) * 1e-6f;

  focLog("R/L: R=%.5f L=%.7f ld=%.7f", (double)r, (double)l, (double)ldlq);

  snprintf(j, sizeof(j),
           "{\"ok\":true,\"r\":%.6f,\"l\":%.8f,\"ldlq\":%.8f}",
           r, l, ldlq);
  return String(j);
}

// ======================= CALCOLO E SCRITTURA =======================
// Base: il file selezionato (483 byte, mcconf completa). Si aggiornano le
// costanti motore e i guadagni, si salva il file (ponte) e si programma il
// VESC con lo stesso contenuto.

String focCalcJson(float rMilliOhm, float lMicroH, float ldlqMicroH, float fluxMilliWb) {
  char j[300];
  if (!(rMilliOhm > 0.1f && rMilliOhm < 2000.0f))
    return String("{\"ok\":false,\"err\":\"R out of range (mOhm)\"}");
  if (!(lMicroH > 0.1f && lMicroH < 100000.0f))
    return String("{\"ok\":false,\"err\":\"L out of range (uH)\"}");
  if (!(fluxMilliWb > 0.01f && fluxMilliWb < 1000.0f))
    return String("{\"ok\":false,\"err\":\"flux out of range (mWb)\"}");
  if (!motorCfgExists(motorCfgActive))
    return String("{\"ok\":false,\"err\":\"selected file missing\"}");

  float r    = rMilliOhm / 1000.0f;
  float l    = lMicroH / 1e6f;
  float ldlq = (ldlqMicroH > 0.0f) ? (ldlqMicroH / 1e6f) : 0.0f;
  float flux = fluxMilliWb / 1000.0f;

  focLogReset();
  focLog("calc: R=%.6f L=%.8f flux=%.7f", (double)r, (double)l, (double)flux);

  uint8_t cfg[FOC_CFG_LEN];
  {
    McconfGuard g;
    if (!g.ownsLock()) return String("{\"ok\":false,\"err\":\"config busy\"}");
    File f = LittleFS.open(motorCfgPath, FILE_READ);
    if (!f) return String("{\"ok\":false,\"err\":\"selected file missing\"}");
    int n = f.read(cfg, FOC_CFG_LEN);
    f.close();
    if (n < FOC_CFG_LEN) return String("{\"ok\":false,\"err\":\"selected file too short\"}");
  }

  const float bw = 1.0f / (FOC_TC_US * 1e-6f);
  float kp   = l * bw;
  float ki   = r * bw;
  float gain = (1.0e-3f / (flux * flux)) * 1e6f;

  floatToBigEndian(r,    &cfg[MCCONF_OFS_FOC_MOTOR_R]);
  floatToBigEndian(l,    &cfg[MCCONF_OFS_FOC_MOTOR_L]);
  floatToBigEndian(flux, &cfg[MCCONF_OFS_FOC_MOTOR_FLUX]);
  if (ldlq > 0.0f) floatToBigEndian(ldlq, &cfg[MCCONF_OFS_FOC_MOTOR_LD_LQ]);
  floatToBigEndian(kp,   &cfg[MCCONF_OFS_FOC_CURRENT_KP]);
  floatToBigEndian(ki,   &cfg[MCCONF_OFS_FOC_CURRENT_KI]);
  floatToBigEndian(gain, &cfg[MCCONF_OFS_FOC_OBSERVER_GAIN]);
  cfg[MCCONF_OFS_MOTOR_TYPE] = MOTOR_TYPE_FOC_VALUE;

  // 1) file ponte
  bool fileOk = false;
  {
    McconfGuard g;
    if (!g.ownsLock()) return String("{\"ok\":false,\"err\":\"config busy\"}");
    memcpy(mcconfBuf, cfg, FOC_CFG_LEN);
    mcconfLen = FOC_CFG_LEN;
    fileOk = saveMcconfToFile();
  }

  // 2) VESC
  bool vescOk = writeMcconfToVesc();
  invalidateWattMaxCache();

  focLog("calc: kp=%.5f ki=%.2f gain=%.0f, file %s, vesc %s",
         (double)kp, (double)ki, (double)gain,
         fileOk ? "OK" : "FAIL", vescOk ? "OK" : "FAIL");

  snprintf(j, sizeof(j),
           "{\"ok\":%s,\"fileOk\":%s,\"vescOk\":%s,"
           "\"r\":%.6f,\"l\":%.8f,\"flux\":%.7f,"
           "\"kp\":%.5f,\"ki\":%.2f,\"gain\":%.0f,\"tc\":%.0f}",
           (fileOk && vescOk) ? "true" : "false",
           fileOk ? "true" : "false", vescOk ? "true" : "false",
           r, l, flux, kp, ki, gain, FOC_TC_US);
  return String(j);
}
