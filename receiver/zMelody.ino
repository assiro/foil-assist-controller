// ======================================================
// zMelody.ino - MELODY SOUND (LispBM sul VESC)
//
// Scrive un'immagine di codice nella flash del VESC e la esegue.
// Formato immagine (come CodeLoader di VESC Tool):
//   [0..3] uint32 BE  lunghezza codice (NUL incluso)
//   [4..5] uint16 BE  CRC16 su (flag + codice)
//   [6..7] uint16 BE  flag (0)
//   [8..]             codice terminato da NUL
//
// Comandi: 131 write, 132 erase, 133 set running.
// Buffer grandi in memoria statica: il task web ha poca pila.
// ======================================================

#define COMM_LISP_WRITE_CODE   131
#define COMM_LISP_ERASE_CODE   132
#define COMM_LISP_SET_RUNNING  133

#define MELODY_PATH "/melody.lbm"
#define MEL_CHUNK   256
#define MEL_MAX     8000

static uint8_t melRx[640];
static uint8_t melPkt[300];
static uint8_t melPayload[5 + MEL_CHUNK];      // comando + offset(4) + dati
static uint8_t melImage[MEL_MAX + 16];

static void melLog(const char *fmt, ...) {
  File f = LittleFS.open("/foclog.txt", "a");
  if (!f) return;
  char buf[90];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  f.printf("%lu MEL %s\n", (unsigned long)millis(), buf);
  f.close();
}

static void melLogReset() {
  File f = LittleFS.open("/foclog.txt", "w");
  if (f) { f.printf("--- melody ---\n"); f.close(); }
}

static int melReadPacket(uint8_t *payload, int maxLen, uint32_t timeoutMs) {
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
        payload[idx++] = b;
        if (idx >= len) state = 4;
        break;
      case 4: state = 5; break;
      case 5: state = 6; break;
      default:
        if (b == 0x03) return idx;
        if (b == 0x02 || b == 0x03) { longPkt = (b == 0x03); state = 1; }
        else { state = 0; }
        idx = 0;
        len = 0;
        break;
    }
  }
  return 0;
}

static bool melExchange(const uint8_t *pl, int plen, uint8_t expect,
                        uint8_t *resp, int *rlen, uint32_t timeoutMs) {
  uint8_t *pkt = melPkt;
  int k = 0;
  if (plen <= 255) {
    pkt[k++] = 0x02;
    pkt[k++] = (uint8_t)plen;
  } else {
    pkt[k++] = 0x03;
    pkt[k++] = (uint8_t)((plen >> 8) & 0xFF);
    pkt[k++] = (uint8_t)(plen & 0xFF);
  }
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
    int len = melReadPacket(melRx, sizeof(melRx), 1500);
    if (len < 0) return false;
    if (len == 0) continue;
    if (melRx[0] == expect) {
      if (rlen) *rlen = len;
      if (resp && len <= 8) memcpy(resp, melRx, len);
      return true;
    }
    esp_task_wdt_reset();
    delay(1);
  }
  return false;
}

static bool melSetRunning(uint8_t run) {
  uint8_t pl[2] = { COMM_LISP_SET_RUNNING, run };
  uint8_t resp[8];
  int rlen = 0;
  if (!melExchange(pl, 2, COMM_LISP_SET_RUNNING, resp, &rlen, 5000)) return false;
  return (rlen >= 2 && resp[1] == 1);
}

static bool melErase() {
  uint8_t pl[1] = { COMM_LISP_ERASE_CODE };
  uint8_t resp[8];
  int rlen = 0;
  if (!melExchange(pl, 1, COMM_LISP_ERASE_CODE, resp, &rlen, 8000)) return false;
  return (rlen >= 2 && resp[1] == 1);
}

static bool melWriteChunk(uint32_t offset, const uint8_t *data, int len) {
  uint8_t *pl = melPayload;
  int q = 0;
  pl[q++] = COMM_LISP_WRITE_CODE;
  pl[q++] = (uint8_t)((offset >> 24) & 0xFF);
  pl[q++] = (uint8_t)((offset >> 16) & 0xFF);
  pl[q++] = (uint8_t)((offset >> 8) & 0xFF);
  pl[q++] = (uint8_t)(offset & 0xFF);
  memcpy(&pl[q], data, len); q += len;

  uint8_t resp[8];
  int rlen = 0;
  if (!melExchange(pl, q, COMM_LISP_WRITE_CODE, resp, &rlen, 3000)) return false;
  if (rlen < 6) return false;
  return resp[1] == 1;
}

// ======================= AVVISO DI INATTIVITA =======================
// Chiamata dal loop quando la tavola resta accesa senza controller.
bool melodyAlert() {
  VescUartGuard uartGuard(pdMS_TO_TICKS(50));
  if (!uartGuard.ownsLock()) return false;
  return melSetRunning(1);
}

// ======================= API DELLA PAGINA =======================

String melodyInfoJson() {
  bool ex = LittleFS.exists(MELODY_PATH);
  unsigned long sz = 0;
  if (ex) {
    File f = LittleFS.open(MELODY_PATH, "r");
    if (f) { sz = (unsigned long)f.size(); f.close(); }
  }
  char j[160];
  snprintf(j, sizeof(j), "{\"exists\":%s,\"size\":%lu}", ex ? "true" : "false", sz);
  return String(j);
}

String melodyProgramJson(uint8_t runAfter) {
  char j[200];
  File f = LittleFS.open(MELODY_PATH, "r");
  if (!f) return String("{\"ok\":false,\"err\":\"melody.lbm missing, upload it first\"}");
  size_t total = f.size();
  if (total == 0 || total > MEL_MAX) {
    f.close();
    return String("{\"ok\":false,\"err\":\"file size not valid\"}");
  }

  int n = f.read(melImage + 8, MEL_MAX);
  f.close();
  if (n <= 0) return String("{\"ok\":false,\"err\":\"read failed\"}");
  if (melImage[8 + n - 1] != 0) { melImage[8 + n] = 0; n++; }

  uint16_t crc = crc16_vesc(melImage + 6, n + 2);
  uint32_t len = (uint32_t)n;
  melImage[0] = (uint8_t)((len >> 24) & 0xFF);
  melImage[1] = (uint8_t)((len >> 16) & 0xFF);
  melImage[2] = (uint8_t)((len >> 8) & 0xFF);
  melImage[3] = (uint8_t)(len & 0xFF);
  melImage[4] = (uint8_t)(crc >> 8);
  melImage[5] = (uint8_t)(crc & 0xFF);
  melImage[6] = 0;
  melImage[7] = 0;

  int imageLen = 8 + n;
  melLogReset();
  melLog("prog start: %d byte", imageLen);

  VescUartGuard uartGuard(pdMS_TO_TICKS(3000));
  if (!uartGuard.ownsLock()) return String("{\"ok\":false,\"err\":\"uart busy\"}");

  melSetRunning(0);
  if (!melErase()) {
    melLog("erase failed");
    return String("{\"ok\":false,\"err\":\"erase failed: LispBM not available?\"}");
  }
  delay(300);

  uint32_t offset = 0;
  bool ok = true;
  while (offset < (uint32_t)imageLen) {
    int left = imageLen - offset;
    int chunk = (left > MEL_CHUNK) ? MEL_CHUNK : left;
    if (left == chunk && (chunk & 3) != 0) {
      int pad = 4 - (chunk & 3);
      for (int i = 0; i < pad; i++) melImage[offset + chunk + i] = 0;
      chunk += pad;
    }
    bool w = melWriteChunk(offset, melImage + offset, chunk);
    if (!w) { delay(80); w = melWriteChunk(offset, melImage + offset, chunk); }
    if (!w) { ok = false; melLog("w %lu failed", (unsigned long)offset); break; }
    offset += (uint32_t)chunk;
  }

  bool ran = false;
  if (ok) ran = runAfter ? melSetRunning(1) : true;
  melLog("fine: ok=%d run=%d", ok ? 1 : 0, ran ? 1 : 0);

  snprintf(j, sizeof(j),
           "{\"ok\":%s,\"bytes\":%d,\"run\":%s}",
           ok ? "true" : "false", imageLen, ran ? "true" : "false");
  return String(j);
}

String melodyPlayJson(uint8_t run) {
  VescUartGuard uartGuard(pdMS_TO_TICKS(3000));
  if (!uartGuard.ownsLock()) return String("{\"ok\":false,\"err\":\"uart busy\"}");
  bool ok = melSetRunning(run ? 1 : 0);
  char j[120];
  snprintf(j, sizeof(j), "{\"ok\":%s}", ok ? "true" : "false");
  return String(j);
}

String melodyEraseJson() {
  VescUartGuard uartGuard(pdMS_TO_TICKS(3000));
  if (!uartGuard.ownsLock()) return String("{\"ok\":false,\"err\":\"uart busy\"}");
  bool ok = melErase();
  char j[120];
  snprintf(j, sizeof(j), "{\"ok\":%s}", ok ? "true" : "false");
  return String(j);
}
