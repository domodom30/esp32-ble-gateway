#include "web.h"
#include <Update.h>
#include <memory>
#include <new>
#include "noble_api.h"
#include "ble_api.h"
#include "led.h"
#include "web_ui.h"
#include "version.h"

// Fenêtre laissée aux boucles serveur pour flusher la réponse TLS ("OK") vers le
// client avant de couper la radio et rebooter (évite les faux « erreur réseau »).
#define ESP_GW_REBOOT_FLUSH_MS 700

HTTPServer *WebManager::server = nullptr;
uint8_t *WebManager::certData = nullptr;
uint8_t *WebManager::pkData = nullptr;
SSLCert *WebManager::cert = nullptr;
HTTPSServer *WebManager::serverSecure = nullptr;
bool WebManager::rebootRequired = false;
uint32_t WebManager::rebootAt = 0;

// Serialize `doc` into an exactly-sized buffer and send it in one write: no
// truncation whatever the content size, and no per-byte TLS writes.
static void sendJson(HTTPResponse *res, JsonDocument &doc)
{
  size_t len = measureJson(doc);
  std::unique_ptr<char[]> out(new (std::nothrow) char[len + 1]);
  if (!out)
  {
    Serial.println("Out of memory serializing JSON response");
    res->setStatusCode(500);
    res->setStatusText("Out of memory");
    res->println("500 Out of memory");
    return;
  }
  serializeJson(doc, out.get(), len + 1);
  res->write((uint8_t *)out.get(), len);
}

// Read the request body (at most ESP_GW_WEBSERVER_MAX_BODY bytes) and parse it
// into `doc`. On failure, replies 413/400/500 itself and returns false.
// The body is never logged: it may carry credentials (WiFi pass, AES key...).
static bool readJsonBody(HTTPRequest *req, HTTPResponse *res, JsonDocument &doc)
{
  if (req->getContentLength() > ESP_GW_WEBSERVER_MAX_BODY)
  {
    Serial.printf("Request entity too large (%u bytes)\n", (unsigned)req->getContentLength());
    res->setStatusCode(413);
    res->setStatusText("Request entity too large");
    res->println("413 Request entity too large");
    return false;
  }

  std::unique_ptr<char[]> body(new (std::nothrow) char[ESP_GW_WEBSERVER_MAX_BODY]);
  if (!body)
  {
    Serial.println("Out of memory reading request body");
    res->setStatusCode(500);
    res->setStatusText("Out of memory");
    res->println("500 Out of memory");
    return false;
  }

  size_t idx = 0;
  // while "not everything read" or "buffer is full"
  while (!req->requestComplete() && idx < ESP_GW_WEBSERVER_MAX_BODY)
  {
    idx += req->readChars(body.get() + idx, ESP_GW_WEBSERVER_MAX_BODY - idx);
  }

  if (!req->requestComplete())
  {
    Serial.println("Request entity too large");
    res->setStatusCode(413);
    res->setStatusText("Request entity too large");
    res->println("413 Request entity too large");
    return false;
  }

  // Length-bounded parse: no NUL terminator needed.
  DeserializationError error = deserializeJson(doc, body.get(), idx);
  if (error != DeserializationError::Ok)
  {
    Serial.printf("Invalid JSON format (%s, %u bytes)\n", error.c_str(), (unsigned)idx);
    res->setStatusCode(400);
    res->setStatusText("Invalid JSON format");
    res->println("400 Invalid JSON format");
    return false;
  }
  return true;
}

// true if `s` is exactly `expectedLen` hexadecimal characters
static bool isHexString(const char *s, size_t expectedLen)
{
  if (strlen(s) != expectedLen)
  {
    return false;
  }
  for (size_t i = 0; i < expectedLen; i++)
  {
    char c = s[i];
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F')))
    {
      return false;
    }
  }
  return true;
}

// true if `s` is a syntactically valid dotted-quad IPv4 address
static bool isValidIPv4(const char *s)
{
  if (s == nullptr)
  {
    return false;
  }
  for (int part = 0; part < 4; part++)
  {
    if (*s < '0' || *s > '9')
    {
      return false; // each octet must start with a digit
    }
    int value = 0;
    int digits = 0;
    while (*s >= '0' && *s <= '9')
    {
      value = value * 10 + (*s - '0');
      if (++digits > 3 || value > 255)
      {
        return false;
      }
      s++;
    }
    if (part < 3)
    {
      if (*s != '.')
      {
        return false;
      }
      s++;
    }
  }
  return *s == '\0';
}

// CSRF guard for every state-changing route. POST alone is not enough: a page on
// another site can auto-submit a cross-origin <form method=post>, and the
// browser attaches the cached Basic Auth credentials. A custom header cannot
// be set by a form, and a cross-origin fetch carrying one needs a CORS
// preflight that this server never grants. Replies 403 itself on failure.
static bool requireActionHeader(HTTPRequest *req, HTTPResponse *res)
{
  if (req->getHeader("X-Gateway-Action") == "1")
  {
    return true;
  }
  Serial.println("Action rejected: missing X-Gateway-Action header");
  res->setStatusCode(403);
  res->setStatusText("Forbidden");
  res->setHeader("Content-Type", "text/plain");
  res->println("403 Missing X-Gateway-Action header");
  return false;
}

bool WebManager::init()
{
  if (!initCertificate())
  {
    Serial.println("Could not init HTTPS certificate");
    return false;
  }

  serverSecure = new HTTPSServer(cert, ESP_GW_WEBSERVER_SECURE_PORT, 1);
  serverSecure->addMiddleware(middlewareAuthentication);
  // GET routes only read. Every POST route changes state and requires the
  // X-Gateway-Action header (see requireActionHeader), so another site cannot
  // trigger it through the browser's cached Basic Auth credentials.
  serverSecure->registerNode(new ResourceNode("/", "GET", handleHome));
  serverSecure->registerNode(new ResourceNode("/config", "GET", handleConfigGet));
  serverSecure->registerNode(new ResourceNode("/config", "POST", handleConfigSet));
  serverSecure->registerNode(new ResourceNode("/led2", "GET", handleLed2Get));
  serverSecure->registerNode(new ResourceNode("/led2", "POST", handleLed2Set));
  serverSecure->registerNode(new ResourceNode("/factoryReset", "POST", handleFactoryReset));
  serverSecure->registerNode(new ResourceNode("/restart", "POST", handleRestart));
  serverSecure->registerNode(new ResourceNode("/update/prepare", "POST", handleOtaPrepare));
  serverSecure->registerNode(new ResourceNode("/update", "POST", handleOtaUpdate));
  serverSecure->setDefaultNode(new ResourceNode("", "", handleNotFound));
  serverSecure->start();

  Serial.println("HTTPS started");
  meminfo();

  server = new HTTPServer(ESP_GW_WEBSERVER_PORT, 1);
  server->setDefaultNode(new ResourceNode("", "", handleRedirect));
  server->start();
  Serial.println("HTTP started");
  meminfo();

  return true;
}

void WebManager::loop()
{
  server->loop();
  serverSecure->loop();
  if (rebootRequired)
  {
    // Laisser les boucles serveur ci-dessus vider la réponse TLS ("OK") vers le
    // client AVANT de couper la radio, sinon le navigateur voit la connexion
    // tomber et croit l'action échouée.
    if (rebootAt == 0)
    {
      rebootAt = millis() + ESP_GW_REBOOT_FLUSH_MS;
    }
    else if (millis() >= rebootAt)
    {
      restartClean();
    }
  }
}

// See declaration: stop the radios before esp_restart() so the next boot
// starts from a clean coexistence state and the device reboots on its own.
void WebManager::restartClean()
{
  Serial.println("Clean restart: stopping radios");
  // BLE may already be deinited (OTA prepare path); guard so we never
  // double-deinit. For a config-save reboot the stack is still up here.
  if (NimBLEDevice::isInitialized())
  {
    BLEApi::stopScan();
    NimBLEDevice::deinit(true);
  }
  // wifioff=true, keep stored credentials (eraseap=false)
  WiFi.disconnect(true, false);
  delay(100);
  ESP.restart();
}

bool WebManager::initCertificate()
{
  if (GwSettings::hasCert())
  {
    Serial.println("Loading stored HTTPS certificate");

    // if name does not match the certificate name, don't load but regenerate instead
    if (strcmp(GwSettings::getCertName(), GwSettings::getName()) == 0)
    {
      Serial.printf("Loaded cert from nvs [%s.local][cert=%d][pk=%d]\n",
                    GwSettings::getCertName(),
                    GwSettings::getCertLen(),
                    GwSettings::getPkLen());

      cert = new SSLCert(GwSettings::getCert(), GwSettings::getCertLen(), GwSettings::getPk(), GwSettings::getPkLen());
    }
  }

  if (cert == nullptr)
  {
    // requires larger stack #define CONFIG_ARDUINO_LOOP_STACK_SIZE 10240
    // should run this in a separate task as sdk can't be configured via platformio.ini
    Serial.println("Generating new HTTPS certificate");

    cert = new SSLCert();
    std::string dn = "CN=";
    dn += GwSettings::getName();
    dn += ".local,O=FancyCompany,C=RO";
    int createCertResult = createSelfSignedCert(
        *cert,
        KEYSIZE_1024,
        dn,
        "20190101000000",
        "20300101000000");

    if (createCertResult != 0)
    {
      Serial.printf("Cerating certificate failed. Error Code = 0x%02X, check SSLCert.hpp for details", createCertResult);
      return false;
    }
    Serial.printf("Creating the certificate was successful [%s.local][cert=%d][pk=%d]\n", GwSettings::getName(), cert->getCertLength(), cert->getPKLength());
    GwSettings::setCertName(GwSettings::getName(), GwSettings::getNameLen());
    GwSettings::setCert(cert->getCertData(), cert->getCertLength());
    GwSettings::setPk(cert->getPKData(), cert->getPKLength());
  }

  return true;
}

void WebManager::middlewareAuthentication(HTTPRequest *req, HTTPResponse *res, std::function<void()> next)
{
  Serial.println("Auth middleware started");
  std::string reqLogin = req->getBasicAuthUser();
  std::string reqPassword = req->getBasicAuthPassword();

  if (reqPassword.length() == 0 || strcmp(GwSettings::getLogin(), reqLogin.c_str()) != 0 || strcmp(GwSettings::getPassword(), reqPassword.c_str()) != 0)
  {
    res->setStatusCode(401);
    res->setStatusText("Unauthorized");
    res->setHeader("Content-Type", "text/plain");
    res->setHeader("WWW-Authenticate", "Basic realm=\"Gateway admin area\"");
    res->println("401. Unauthorized");
    Serial.println("Auth failed");
  }
  else
  {
    Serial.println("Auth success");
    next();
  }
}

void WebManager::handleHome(HTTPRequest *req, HTTPResponse *res)
{
  // Revalidation: the page only changes with the firmware, so a browser that
  // already holds this version gets an empty 304. Unlike the ~35 KB page (which
  // overflows the keep-alive buffer and forces Connection: close), the 304 fits
  // it, so the following GET /config reuses the same TLS session.
  res->setHeader("ETag", INDEX_HTML_GZ_ETAG);
  // no-cache = cache but revalidate on every visit (picks up a new UI at once)
  res->setHeader("Cache-Control", "no-cache");
  if (req->getHeader("If-None-Match") == INDEX_HTML_GZ_ETAG)
  {
    res->setStatusCode(304);
    res->setStatusText("Not Modified");
    return;
  }

  res->setHeader("Content-Type", "text/html");
  res->setHeader("Content-Encoding", "gzip");

  // Servi depuis la flash mémoire-mappée (cache/XIP), pas SPIFFS : lire la page
  // via SPIFFS déclenchait un spi_flash_read qui, sous WiFi/TLS/coex actifs,
  // deadlockait la désactivation du cache inter-cœurs et figeait la tâche loop()
  // (web mort, ping vivant) jusqu'à un débranchement. Un simple write mémoire ne
  // peut pas bloquer ainsi. La page est régénérée par tools/gen_web_ui.py.
  res->write(INDEX_HTML_GZ, INDEX_HTML_GZ_LEN);
}

void WebManager::handleConfigGet(HTTPRequest *req, HTTPResponse *res)
{
  // No Connection: close: the JSON fits the keep-alive buffer, so the browser
  // can reuse this TLS session (a new handshake costs ~0.5-1.5 s on the ESP32).
  res->setHeader("Content-Type", "application/json");

  JsonDocument config;
  config["name"] = GwSettings::getName();
  config["login"] = GwSettings::getLogin();

  if (GwSettings::getSsidLen() > 0)
  {
    config["wifi_ssid"] = GwSettings::getSsid();
  }

  if (GwSettings::getPassLen() > 0)
  {
    config["wifi_pass"] = GwSettings::getPass();
  }

  config["aes_key"] = GwSettings::getAes();
  config["ble_token"] = GwSettings::getBleToken();

  // Static IP (empty strings if not configured)
  config["static_ip"] = GwSettings::getStaticIp() ? GwSettings::getStaticIp() : "";
  config["static_mask"] = GwSettings::getStaticMask() ? GwSettings::getStaticMask() : "";
  config["static_gw"] = GwSettings::getStaticGw() ? GwSettings::getStaticGw() : "";
  config["static_dns"] = GwSettings::getStaticDns() ? GwSettings::getStaticDns() : "";

  // Read-only, informational (ignored by handleConfigSet)
  config["mac"] = WiFi.macAddress();
  config["fw_version"] = FW_VERSION;
  // LED2 state, so the UI loads everything in one request (GET /led2 is kept
  // for compatibility)
  config["led2_enabled"] = GwSettings::getLed2Enabled();
  config["led2_connected"] = NobleApi::isHaConnected();

  sendJson(res, config);
  config.clear();

  meminfo();
}

void WebManager::handleConfigSet(HTTPRequest *req, HTTPResponse *res)
{
  res->setHeader("Connection", "close");
  if (!requireActionHeader(req, res))
  {
    return;
  }

  JsonDocument config;
  if (!readJsonBody(req, res, config))
  {
    return;
  }

  // Reject an invalid AES key before applying any change (atomic)
  const char *aesKeyCheck = config["aes_key"];
  if (aesKeyCheck && strlen(aesKeyCheck) > 0 && !isHexString(aesKeyCheck, BLOCK_SIZE * 2))
  {
    Serial.println("Invalid AES key");
    res->setStatusCode(400);
    res->setStatusText("Invalid AES key");
    res->setHeader("Content-Type", "text/plain");
    res->println("400 Invalid AES key (expected 32 hex chars)");
    return;
  }

  // Reject an incomplete/invalid static IP set before applying anything.
  // Partial/invalid static config bricks the device (unreachable, no AP
  // fallback once associated), so enforce all-or-nothing here (atomic).
  {
    const char *sipChk = config["static_ip"];
    const char *smskChk = config["static_mask"];
    const char *sgwChk = config["static_gw"];
    const char *sdnsChk = config["static_dns"];
    bool ipSet = sipChk && strlen(sipChk) > 0;
    bool mskSet = smskChk && strlen(smskChk) > 0;
    bool gwSet = sgwChk && strlen(sgwChk) > 0;
    bool dnsSet = sdnsChk && strlen(sdnsChk) > 0;
    if (ipSet || mskSet || gwSet)
    {
      if (!(ipSet && mskSet && gwSet) ||
          !isValidIPv4(sipChk) || !isValidIPv4(smskChk) || !isValidIPv4(sgwChk) ||
          (dnsSet && !isValidIPv4(sdnsChk)))
      {
        Serial.println("Invalid static IP configuration");
        res->setStatusCode(400);
        res->setStatusText("Invalid static IP");
        res->setHeader("Content-Type", "text/plain");
        res->println("400 Invalid static IP (need valid ip+mask+gw, or leave all empty for DHCP)");
        return;
      }
    }
  }

  Serial.println("Checking for config changes");

  const char *name = config["name"];
  if (name && strlen(name) > 0)
  {
    Serial.printf("Setting new name [%s]\n", name);
    GwSettings::setName(name, strlen(name) + 1);
    rebootRequired = true;
  }

  const char *newPassword = config["password"];
  if (newPassword && strlen(newPassword) > 0)
  {
    Serial.printf("Setting new admin password\n");
    GwSettings::setPassword(newPassword, strlen(newPassword) + 1);
    rebootRequired = true;
  }

  const char *newLogin = config["login"];
  if (newLogin && strlen(newLogin) > 0)
  {
    Serial.printf("Setting new admin login [%s]\n", newLogin);
    GwSettings::setLogin(newLogin, strlen(newLogin) + 1);
    rebootRequired = true;
  }

  const char *ssid = config["wifi_ssid"];
  if (ssid && strlen(ssid) > 0)
  {
    Serial.printf("Setting new WiFi SSID [%s]\n", ssid);
    GwSettings::setSsid(ssid, strlen(ssid) + 1);
    rebootRequired = true;
  }

  const char *pass = config["wifi_pass"];
  if (pass && strlen(pass) > 0)
  {
    Serial.printf("Setting new WiFi Password\n");
    GwSettings::setPass(pass, strlen(pass) + 1);
    rebootRequired = true;
  }

  const char *sip = config["static_ip"];
  const char *smsk = config["static_mask"];
  const char *sgw = config["static_gw"];
  const char *sdns = config["static_dns"];
  // empty string = disable static IP
  if (sip != nullptr)
  {
    GwSettings::setStaticIp(sip, strlen(sip) + 1);
    rebootRequired = true;
  }
  if (smsk != nullptr)
  {
    GwSettings::setStaticMask(smsk, strlen(smsk) + 1);
    rebootRequired = true;
  }
  if (sgw != nullptr)
  {
    GwSettings::setStaticGw(sgw, strlen(sgw) + 1);
    rebootRequired = true;
  }
  if (sdns != nullptr)
  {
    GwSettings::setStaticDns(sdns, strlen(sdns) + 1);
    rebootRequired = true;
  }
  if (sip != nullptr)
  {
    if (GwSettings::hasStaticIp())
    {
      Serial.printf("Static IP set: %s\n", GwSettings::getStaticIp());
    }
    else
    {
      Serial.println("Static IP cleared -> DHCP");
    }
  }

  const char *bleToken = config["ble_token"];
  if (bleToken && strlen(bleToken) > 0)
  {
    Serial.println("Setting new BLE token");
    GwSettings::setBleToken(bleToken, strlen(bleToken) + 1);
    rebootRequired = true;
  }

  const char *aesKey = config["aes_key"];
  if (aesKey && strlen(aesKey) > 0)
  {
    Serial.println("Setting new AES key");
    GwSettings::setAes(aesKey, strlen(aesKey) + 1);
    rebootRequired = true;
  }

  res->setHeader("Content-Type", "text/plain");
  res->setStatusCode(200);
  res->setStatusText("OK");
  res->print("OK");

  if (rebootRequired)
  {
    Serial.println("Rebooting");
  }
  meminfo();
}

void WebManager::handleLed2Get(HTTPRequest *req, HTTPResponse *res)
{
  res->setHeader("Content-Type", "application/json");

  JsonDocument doc;
  doc["enabled"] = GwSettings::getLed2Enabled();
  doc["connected"] = NobleApi::isHaConnected();

  sendJson(res, doc);
}

void WebManager::handleLed2Set(HTTPRequest *req, HTTPResponse *res)
{
  if (!requireActionHeader(req, res))
  {
    return;
  }
  JsonDocument doc;
  if (!readJsonBody(req, res, doc))
  {
    return;
  }

  if (!doc["enabled"].is<bool>())
  {
    res->setStatusCode(400);
    res->setStatusText("Invalid JSON format");
    res->println("400 Invalid JSON format");
    return;
  }

  bool enabled = doc["enabled"];
  GwSettings::setLed2Enabled(enabled);

  res->setHeader("Content-Type", "application/json");
  res->setStatusCode(200);
  res->setStatusText("OK");

  JsonDocument resp;
  resp["enabled"] = enabled;
  resp["connected"] = NobleApi::isHaConnected();
  sendJson(res, resp);
}

void WebManager::handleFactoryReset(HTTPRequest *req, HTTPResponse *res)
{
  if (!requireActionHeader(req, res))
  {
    return;
  }
  GwSettings::clear();
  res->setHeader("Content-Type", "text/html");
  res->setHeader("Connection", "close");
  res->setStatusCode(200);
  res->setStatusText("OK");
  res->print("OK");

  Serial.println("Rebooting");
  rebootRequired = true;
}

void WebManager::handleRestart(HTTPRequest *req, HTTPResponse *res)
{
  if (!requireActionHeader(req, res))
  {
    return;
  }
  res->setHeader("Content-Type", "text/plain");
  res->setHeader("Connection", "close");
  res->setStatusCode(200);
  res->setStatusText("OK");
  res->print("OK");

  Serial.println("Restart requested via web");
  rebootRequired = true;
}

// Prépare l'appareil pour l'OTA : la connexion TLS coûte ~65 Ko de heap et le
// transfert soutenu de ~1,5 Mo affame lwIP (allocation des pbuf) — l'upload gèle
// alors vers ~35 %. On libère la pile NimBLE résidente (~30-50 Ko) AVANT le POST,
// via cette requête légère qui, elle, passe même avec peu de heap. Le BLE sera
// réinitialisé au prochain boot (NobleApi::init), juste après le reboot post-OTA.
void WebManager::handleOtaPrepare(HTTPRequest *req, HTTPResponse *res)
{
  if (!requireActionHeader(req, res))
  {
    return;
  }
  res->setHeader("Content-Type", "text/plain");
  res->setHeader("Connection", "close");

  Serial.println("OTA prepare: freeing BLE stack");
  meminfo();

  // Quiescer la radio puis libérer toute la pile Bluetooth.
  BLEApi::stopScan();
  NimBLEDevice::deinit(true);

  meminfo();

  res->setStatusCode(200);
  res->setStatusText("OK");
  res->print("OK");
}

void WebManager::handleOtaUpdate(HTTPRequest *req, HTTPResponse *res)
{
  res->setHeader("Content-Type", "text/plain");
  res->setHeader("Connection", "close");
  // checked before Update.begin(): a rejected upload never touches the flash
  if (!requireActionHeader(req, res))
  {
    return;
  }

  size_t contentLength = req->getContentLength();
  size_t freeSpace = ESP.getFreeSketchSpace();

  // refuse empty uploads or images larger than the inactive OTA slot
  if (contentLength == 0 || contentLength > freeSpace)
  {
    Serial.printf("OTA rejected: size=%u free=%u\n", (unsigned)contentLength, (unsigned)freeSpace);
    res->setStatusCode(400);
    res->setStatusText("Bad Request");
    res->print("FAIL invalid firmware size");
    return;
  }

  if (!Update.begin(contentLength))
  {
    Serial.printf("OTA begin failed: %s\n", Update.errorString());
    res->setStatusCode(500);
    res->setStatusText("Internal Server Error");
    res->print("FAIL ");
    res->print(Update.errorString());
    return;
  }

  Serial.printf("OTA started: %u bytes\n", (unsigned)contentLength);

  uint8_t otaBuffer[1024];
  size_t written = 0;
  while (!req->requestComplete())
  {
    size_t n = req->readBytes(otaBuffer, sizeof(otaBuffer));
    if (n == 0)
    {
      // readBytes est non bloquant (select() timeout 0) : 0 = pas encore de
      // donnees, pas fin de flux. Ceder la main (WDT/coex WiFi-BLE) et retenter,
      // sinon un break premature avorte l'upload (blocage a ~35%).
      delay(1);
      continue;
    }
    if (Update.write(otaBuffer, n) != n)
    {
      Serial.printf("OTA write failed: %s\n", Update.errorString());
      Update.abort();
      res->setStatusCode(500);
      res->setStatusText("Internal Server Error");
      res->print("FAIL ");
      res->print(Update.errorString());
      return;
    }
    written += n;
    // Ceder la main a chaque iteration : l'ecriture flash soutenue monopolise
    // le core et affamerait la tache IDLE (Task Watchdog) sans ce yield.
    delay(0);
  }

  if (written != contentLength || !Update.end(true))
  {
    Serial.printf("OTA end failed (%u/%u): %s\n",
                  (unsigned)written, (unsigned)contentLength, Update.errorString());
    if (!Update.isFinished())
    {
      Update.abort();
    }
    res->setStatusCode(500);
    res->setStatusText("Internal Server Error");
    res->print("FAIL ");
    res->print(Update.errorString());
    return;
  }

  Serial.println("OTA success, rebooting");
  res->setStatusCode(200);
  res->setStatusText("OK");
  res->print("OK");
  rebootRequired = true;
}

void WebManager::handleRedirect(HTTPRequest *req, HTTPResponse *res)
{
  res->setHeader("Connection", "close");

  std::string dn;
  dn = "https://";
  dn += GwSettings::getName();
  dn += ".local";
  res->setHeader("Location", dn);
  res->setStatusCode(301);
  res->setStatusText("Moved Permanently");
}

void WebManager::handleNotFound(HTTPRequest *req, HTTPResponse *res)
{
  res->setHeader("Content-Type", "text/html");
  res->setHeader("Connection", "close");
  res->setStatusCode(404);
  res->setStatusText("NOT FOUND");
  res->println("NOT FOUND");
}