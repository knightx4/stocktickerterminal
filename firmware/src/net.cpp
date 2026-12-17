#include "net.h"

#include <FFat.h>
#include <HTTPClient.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <WiFiManager.h>
#include <esp_ota_ops.h>
#include <esp_task_wdt.h>

#include "config.h"
#include "ota.h"

NetStatus netStatus;

namespace {

SemaphoreHandle_t bundleMutex;
bool markedValid = false;  // this image has proven itself (first good fetch)
Bundle* current = nullptr;   // owned by the net task; display reads it under the mutex
constexpr int kMaxAnims = 3;          // birthday + a bell, with room to spare
Animation* anims[kMaxAnims] = {};     // same rules as `current`
uint32_t nextAnimTryMs = 0;           // back-off after a failed animation download
String lastError;
WiFiManager wm;

constexpr const char* kCachePath = "/bundle.bin";
bool ffatOk = false;
uint32_t savedCrc = 0;
uint32_t lastSaveMs = 0;

// Stream adapter that collects an HTTP body into a growing PSRAM buffer.
// HTTPClient::writeToStream() handles chunked transfer encoding for us.
class BufferStream : public Stream {
 public:
  uint8_t* buf = nullptr;
  size_t len = 0, cap = 0;
  size_t limit = cfg::kMaxBundleBytes;
  bool overflow = false;

  ~BufferStream() { free(buf); }
  uint8_t* release() { uint8_t* b = buf; buf = nullptr; len = cap = 0; return b; }

  size_t write(uint8_t c) override { return write(&c, 1); }
  size_t write(const uint8_t* data, size_t n) override {
    esp_task_wdt_reset();
    if (len + n > limit) { overflow = true; return 0; }
    if (len + n > cap) {
      size_t newCap = max(cap * 2, len + n + 16 * 1024);
      newCap = min(newCap, limit);
      uint8_t* nb = (uint8_t*)ps_realloc(buf, newCap);
      if (!nb) { overflow = true; return 0; }
      buf = nb;
      cap = newCap;
    }
    memcpy(buf + len, data, n);
    len += n;
    return n;
  }
  int available() override { return 0; }
  int read() override { return -1; }
  int peek() override { return -1; }
  void flush() override {}
};

void setError(const String& e) {
  lastError = e;
  Serial.println("[net] " + e);
}

// Replaces the current bundle. Takes ownership of `fresh`.
void swapIn(Bundle* fresh) {
  xSemaphoreTake(bundleMutex, portMAX_DELAY);
  Bundle* old = current;
  current = fresh;
  xSemaphoreGive(bundleMutex);
  if (old) { freeBundle(old); delete old; }
}

// ---------------------------------------------------------------- flash cache

void loadCache() {
  ffatOk = FFat.begin(true);  // formats the partition the first time
  if (!ffatOk) { Serial.println("[net] FFat mount failed; no offline cache"); return; }
  File f = FFat.open(kCachePath, "r");
  if (!f) return;
  size_t size = f.size();
  uint8_t* data = size && size <= cfg::kMaxBundleBytes ? (uint8_t*)ps_malloc(size) : nullptr;
  if (data && f.read(data, size) == size) {
    Bundle* b = new Bundle();
    String err;
    if (parseBundle(data, size, *b, err)) {
      b->fromCache = true;
      savedCrc = b->contentCrc;
      swapIn(b);
      Serial.printf("[net] Loaded cached bundle (%u bytes, %u screens)\n", size, b->screenCount);
      data = nullptr;
    } else {
      delete b;
      Serial.println("[net] Cached bundle invalid: " + err);
    }
  }
  free(data);
  f.close();
}

// Writing to flash pauses the panel's refresh timer (its interrupt can't run
// while flash is busy), which shows as a brief burst of garbled colour. So we
// save only when the screens actually changed, at most every kSaveIntervalMs,
// and only while the panel is dimmed for the night - unless there is no saved
// copy at all yet.
void maybeSaveCache() {
  if (!ffatOk) return;
  if (lastSaveMs && millis() - lastSaveMs < cfg::kSaveIntervalMs) return;
  // Only this task frees bundles, so `current` stays valid while we write it.
  Bundle* b = current;
  if (!b || b->fromCache || b->contentCrc == savedCrc) return;
  bool haveCopy = savedCrc != 0;
  if (haveCopy && b->brightness > cfg::kSaveMaxBrightness) return;
  lastSaveMs = millis();
  File f = FFat.open("/bundle.tmp", "w");
  if (!f) return;
  bool ok = f.write(b->data, b->size) == b->size;
  f.close();
  if (ok) {
    FFat.remove(kCachePath);
    ok = FFat.rename("/bundle.tmp", kCachePath);
  }
  if (ok) savedCrc = b->contentCrc;
  Serial.printf("[net] Saved bundle to flash: %s\n", ok ? "ok" : "FAILED");
}

// ---------------------------------------------------------------- fetching

bool fetchBundle() {
  WiFiClientSecure client;
  // TODO: pin a root CA. Without it the connection is encrypted but the
  // server is not authenticated.
  client.setInsecure();
  HTTPClient http;
  http.setConnectTimeout(cfg::kHttpTimeoutMs);
  http.setTimeout(cfg::kHttpTimeoutMs);
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  // fw tells the server we can play animations (firmware 3+).
  String url = String(SERVER_URL) + "/api/bundle?t=" + DEVICE_TOKEN + "&fw=" + String(FW_VERSION);
  if (!http.begin(client, url)) { setError("bundle: bad URL"); return false; }
  int code = http.GET();
  if (code != 200) {
    setError("bundle: HTTP " + String(code) + " " + http.errorToString(code));
    http.end();
    return false;
  }
  BufferStream body;
  int written = http.writeToStream(&body);
  http.end();
  if (written < 0 || body.overflow) {
    setError("bundle: read failed " + String(written));
    return false;
  }

  size_t len = body.len;
  uint8_t* data = body.release();
  Bundle* b = new Bundle();
  String err;
  if (!parseBundle(data, len, *b, err)) {
    free(data);
    delete b;
    setError("bundle: " + err);
    return false;
  }
  b->fetchedAtMs = millis();
  swapIn(b);
  netStatus.lastSuccessMs = millis();
  lastError = "";

  // A freshly OTA-updated image proves itself by fetching data once. Only do
  // it once per boot: it can write to flash, which disturbs the panel.
  if (!markedValid) {
    esp_ota_mark_app_valid_cancel_rollback();
    markedValid = true;
  }
  return true;
}

// After an over-the-air update the new image is "pending" until its first
// good fetch. If that hasn't happened within kOtaProveMs (it runs but can't
// load data), give up and boot the previous firmware, so nobody has to
// unplug the ticker. Images flashed over USB are never pending.
void checkOtaProbation() {
  static int state = -1;  // -1 unknown, 0 not pending, 1 pending
  if (state == 0 || markedValid) return;
  if (state < 0) {
    esp_ota_img_states_t s;
    const esp_partition_t* running = esp_ota_get_running_partition();
    state = (running && esp_ota_get_state_partition(running, &s) == ESP_OK &&
             s == ESP_OTA_IMG_PENDING_VERIFY) ? 1 : 0;
    if (state) Serial.println("[net] New firmware on probation until its first good fetch");
    return;
  }
  if (millis() > cfg::kOtaProveMs) {
    Serial.println("[net] New firmware never fetched data; rolling back");
    esp_ota_mark_app_invalid_rollback_and_reboot();
  }
}

// ---------------------------------------------------------------- animations

// Animations the current bundle refers to (birthday screen, bell events),
// downloaded once each and kept in PSRAM only, matched by CRC.

bool animWanted(const Bundle* b, uint32_t crc) {
  if (!b) return false;
  for (int i = 0; i < b->screenCount; i++)
    if (b->screens[i].kind == kScreenAnimation && b->screens[i].assetCrc == crc) return true;
  for (int i = 0; i < b->eventCount; i++)
    if (b->events[i].assetCrc == crc) return true;
  return false;
}

bool animHave(uint32_t crc) {
  for (Animation* a : anims)
    if (a && a->crc == crc) return true;
  return false;
}

// Downloads one animation; returns it (owned by caller) or nullptr.
Animation* downloadAnimation(const char* id, uint32_t wantCrc, uint32_t wantSize) {
  WiFiClientSecure client;
  client.setInsecure();  // TODO: pin a root CA (same as fetchBundle)
  HTTPClient http;
  http.setConnectTimeout(cfg::kHttpTimeoutMs);
  http.setTimeout(cfg::kHttpTimeoutMs);
  String url = String(SERVER_URL) + "/api/asset?id=" + id + "&t=" + DEVICE_TOKEN;
  if (!http.begin(client, url)) { setError("asset: bad URL"); return nullptr; }
  int code = http.GET();
  if (code != 200) {
    setError("asset " + String(id) + ": HTTP " + String(code));
    http.end();
    return nullptr;
  }
  BufferStream body;
  body.limit = kMaxAssetBytes;
  int written = http.writeToStream(&body);
  http.end();
  if (written < 0 || body.overflow || body.len != wantSize) {
    setError("asset " + String(id) + ": read " + String(body.len) + " of " + String(wantSize));
    return nullptr;
  }
  uint32_t crc = crc32Of(body.buf, body.len);
  if (crc != wantCrc) { setError("asset " + String(id) + ": checksum mismatch"); return nullptr; }

  size_t len = body.len;
  uint8_t* data = body.release();
  Animation* a = new Animation();
  String err;
  if (!parseAnimation(data, len, *a, err)) {
    free(data);
    delete a;
    setError("asset " + String(id) + ": " + err);
    return nullptr;
  }
  a->crc = crc;
  strlcpy(a->id, id, sizeof a->id);
  Serial.printf("[net] Animation '%s' ready: %u frames, %u ms, %u bytes\n", a->id, a->count,
                (unsigned)a->totalMs, (unsigned)len);
  return a;
}

void ensureAnimations() {
  Bundle* b = current;  // only this task replaces bundles
  if (!b) return;

  // Drop animations the bundle no longer mentions (e.g. a bell after it rang).
  for (Animation*& slot : anims) {
    if (slot && !animWanted(b, slot->crc)) {
      xSemaphoreTake(bundleMutex, portMAX_DELAY);
      Animation* old = slot;
      slot = nullptr;
      xSemaphoreGive(bundleMutex);
      freeAnimation(old);
      delete old;
    }
  }

  if (nextAnimTryMs && (int32_t)(millis() - nextAnimTryMs) < 0) return;

  // Events first: they ring at a fixed time, so they are the urgent ones.
  struct Want { const char* id; uint32_t crc, size; } wants[kMaxEvents + kMaxScreens];
  int n = 0;
  for (int i = 0; i < b->eventCount; i++)
    wants[n++] = {b->events[i].assetId, b->events[i].assetCrc, b->events[i].assetSize};
  for (int i = 0; i < b->screenCount; i++)
    if (b->screens[i].kind == kScreenAnimation)
      wants[n++] = {b->screens[i].assetId, b->screens[i].assetCrc, b->screens[i].assetSize};

  for (int i = 0; i < n; i++) {
    if (animHave(wants[i].crc)) continue;
    int free_slot = -1;
    for (int k = 0; k < kMaxAnims; k++)
      if (!anims[k]) { free_slot = k; break; }
    if (free_slot < 0) return;  // full; wait for the next bundle to release one
    Animation* a = downloadAnimation(wants[i].id, wants[i].crc, wants[i].size);
    if (!a) {
      nextAnimTryMs = millis() + 60UL * 1000;  // retry in a minute
      return;
    }
    xSemaphoreTake(bundleMutex, portMAX_DELAY);
    anims[free_slot] = a;
    xSemaphoreGive(bundleMutex);
  }
  nextAnimTryMs = 0;
}

// ---------------------------------------------------------------- Wi-Fi

void startPortal() {
  Serial.println("[net] Opening Wi-Fi setup portal");
  wm.setConfigPortalTimeout(cfg::kPortalOpenSeconds);
  wm.startConfigPortal(cfg::kPortalName);
}

void netTask(void*) {
  esp_task_wdt_add(nullptr);

  uint32_t nextFetchMs = 0, nextPingMs = 0, retryDelayMs = cfg::kRetryMinMs;
  uint32_t offlineSinceMs = millis();  // start of the current outage (or of the last portal)
  bool wasConnected = false, wasPortal = wm.getConfigPortalActive();

  while (true) {
    esp_task_wdt_reset();
    checkOtaProbation();
    uint32_t now = millis();

    bool portal = wm.getConfigPortalActive();
    if (portal && wm.process()) Serial.println("[net] Portal: new Wi-Fi saved and connected");
    portal = wm.getConfigPortalActive();
    if (wasPortal && !portal && WiFi.status() != WL_CONNECTED) {
      // Portal timed out: go back to retrying the saved network. WiFiManager
      // pauses station mode while the portal is open, so restart it here.
      Serial.println("[net] Portal closed; retrying saved Wi-Fi");
      WiFi.mode(WIFI_STA);
      WiFi.begin();
      offlineSinceMs = now;
    }
    wasPortal = portal;
    netStatus.portalActive = portal;

    bool connected = WiFi.status() == WL_CONNECTED;
    netStatus.connected = connected;
    if (connected && !wasConnected) {
      Serial.printf("[net] Wi-Fi connected, IP %s, RSSI %d\n", WiFi.localIP().toString().c_str(),
                    WiFi.RSSI());
      if (portal) wm.stopConfigPortal();
      nextFetchMs = now;  // fetch right away
      nextPingMs = now;
    }
    if (!connected && wasConnected) offlineSinceMs = now;
    wasConnected = connected;

    if (connected) {
      if ((int32_t)(now - nextFetchMs) >= 0) {
        if (fetchBundle()) {
          ensureAnimations();
          Bundle* b = current;
          nextFetchMs = millis() + (b ? b->pollSeconds * 1000UL : cfg::kDefaultPollMs);
          retryDelayMs = cfg::kRetryMinMs;
        } else {
          nextFetchMs = millis() + retryDelayMs;
          uint32_t maxRetry = current ? current->pollSeconds * 1000UL : cfg::kDefaultPollMs;
          retryDelayMs = min(retryDelayMs * 2, max(maxRetry, cfg::kRetryMinMs));
        }
      }
      if ((int32_t)(now - nextPingMs) >= 0) {
        nextPingMs = millis() + cfg::kPingIntervalMs;
        sendPingAndMaybeUpdate();  // may reboot into new firmware
      }
      maybeSaveCache();
    } else if (!portal && now - offlineSinceMs > cfg::kOfflineBeforePortalMs) {
      // Long outage: maybe the Wi-Fi changed. Offer the portal for a while;
      // when it times out we go back to retrying the saved network.
      startPortal();
    }

    vTaskDelay(pdMS_TO_TICKS(20));
  }
}

void wifiBegin(bool forcePortal) {
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.setSleep(false);  // steadier latency; power is not a concern here
  wm.setConfigPortalBlocking(false);
  wm.setConnectTimeout(20);  // when testing credentials entered in the portal
  wm.setDebugOutput(false);
  wm.setTitle("Stock Ticker");
  if (forcePortal || !wm.getWiFiIsSaved()) {
    startPortal();
  } else {
    // Saved network: keep retrying in the background. We deliberately don't
    // open the portal on a quick failure, because after a power cut the
    // router usually takes longer to boot than we do.
    WiFi.begin();
  }
}

void netTaskEntry(void* arg) {
  wifiBegin((bool)arg);
  netTask(nullptr);
}

}  // namespace

void netInit() {
  bundleMutex = xSemaphoreCreateMutex();
  netStatus.bootMs = millis();
  loadCache();
}

void netBegin(bool forcePortal) {
  // Core 0 alongside the Wi-Fi stack; the display loop stays on core 1.
  xTaskCreatePinnedToCore(netTaskEntry, "net", 16384, (void*)forcePortal, 1, nullptr, 0);
}

const Animation* lockedAnimation(uint32_t crc) {
  for (Animation* a : anims)
    if (a && a->crc == crc) return a;
  return nullptr;
}

Bundle* lockBundle() {
  xSemaphoreTake(bundleMutex, portMAX_DELAY);
  return current;
}

void unlockBundle() { xSemaphoreGive(bundleMutex); }

String netLastError() { return lastError; }
