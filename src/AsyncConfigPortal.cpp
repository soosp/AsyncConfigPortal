/**
 * @file AsyncConfigPortal.cpp
 * @brief Implementation of the AsyncConfigPortal base class.
 */

#include <atomic>

#include "AsyncConfigPortal.h"
#include "ConfigWebPages.h"    // PROGMEM HTML/CSS for the built-in pages
#include "WebFormUtils.h"      // String-free POST helpers
#include "FirmwareMarker.h"    // OTA firmware identity validation
#include "detail/origin_check.h" // cross-site request check
#include "detail/image_crc.h"    // OTA image integrity
#if defined(ARDUINO_ARCH_ESP8266)
#  include <coredecls.h>         // can_yield(): cont context or system context
#endif

#if defined(ARDUINO_ARCH_ESP32)
#  include <Update.h>
#  include <esp_system.h>
#  include <esp_ota_ops.h>
#  include <esp_partition.h>
#  include <esp_timer.h>
#  include <Preferences.h>
#  define ACP_UPDATE_ERR Update.errorString()             // const char*
#elif defined(ARDUINO_ARCH_ESP8266)
#  include <Updater.h>       // the core's OTA updater (Update global)
#  include <eboot_command.h> // where the updater left the new image
#  define ACP_UPDATE_ERR Update.getErrorString().c_str()  // used inline only:
                                                          // the temporary String
                                                          // lives through the call
#endif
#include <stdarg.h>

// -----------------------------------------------------------------------------
// Construction
// -----------------------------------------------------------------------------

AsyncConfigPortal::AsyncConfigPortal(uint16_t port)
    : _server(port) {
}

// -----------------------------------------------------------------------------
// Lifecycle
// -----------------------------------------------------------------------------

void AsyncConfigPortal::begin(HttpDigestAuth& auth) {
    _auth = &auth;

    // 0. Cross-site request check, server-wide: it runs before the handler of
    //    every route, whoever registered it. Upload data reaches its handler
    //    before this runs, so the upload handlers check each chunk as well.
    _server.addMiddleware([this](AsyncWebServerRequest* req, ArMiddlewareNext next) {
#if ACP_DETAIL_LOW_HEAP_GUARD
        // Short of memory: refuse a read at once rather than let its handler
        // build a response the heap cannot hold (detail/load_config.h). Reads
        // only — a POST is something the user did and is waiting for, and an
        // upload has already been written by the time this runs. A page's
        // script retries what it is refused, so its requests give way first;
        // pages and their assets only when serving them would fail anyway.
        if (!_changesState(req)) {
            const bool fromScript = req->hasHeader("X-Requested-With");
            const uint32_t floor  = fromScript ? CONFIG_PORTAL_MIN_FREE_BLOCK
                                               : CONFIG_PORTAL_MIN_FREE_BLOCK_ASSETS;
            if (floor > 0 && _largestFreeBlock() < floor) {
                _refuseLowHeap(req, fromScript);
                return;
            }
        }
#endif
        if (_changesState(req) && !originAllowed(req)) {
            req->send(403, "text/plain",
                      "Refused: the request did not come from this device's own pages "
                      "(Origin/Referer check).");
            return;
        }
        if (_changesState(req)) _confirmOnRequest(req);
        next();
    });

    // 1. Common system endpoints (/css, /favicon, /menu, /project, /chkauth,
    //    /logout) and the default Status data endpoint.
    _registerSystemRoutes();

    // 2. Built-in pages every project gets: Status (first) and Other (last).
    //    Status uses the overridable statusPageHtml(); Other is fully built-in.
    addPage("/", "Status", statusPageHtml(), AuthLevel::None, MENU_STATUS);
    _registerOtherPage();

    // 3. Subclass adds its project-specific pages (and the Network page).
    registerRoutes();

    // 4. Fire up the server.
    _server.begin();

    // 5. An updated firmware confirms itself after a while (or the
    //    application does); see setFirmwareConfirmDelay().
    _beginFirmwareConfirm();
}

// -----------------------------------------------------------------------------
// Firmware confirmation (ESP32 app rollback)
// -----------------------------------------------------------------------------
//
// The core's initArduino() confirms a pending image before setup() unless
// verifyRollbackLater() says to wait. The core declares it weak, in C; this
// definition takes its place in every build that links the portal.

#if defined(ARDUINO_ARCH_ESP32) && defined(CONFIG_APP_ROLLBACK_ENABLE)
extern "C" bool verifyRollbackLater() { return true; }

bool AsyncConfigPortal::firmwarePending() {
    const esp_partition_t* running = esp_ota_get_running_partition();
    esp_ota_img_states_t state;
    return running != nullptr &&
           esp_ota_get_state_partition(running, &state) == ESP_OK &&
           state == ESP_OTA_IMG_PENDING_VERIFY;
}

bool AsyncConfigPortal::confirmFirmware() {
    if (!firmwarePending()) return true;
    return esp_ota_mark_app_valid_cancel_rollback() == ESP_OK;
}

bool AsyncConfigPortal::firmwareRolledBack() {
    return esp_ota_get_last_invalid_partition() != nullptr;
}

// Once per rolled-back image: its ELF SHA-256 (8 bytes of it) is kept in NVS
// while the other slot holds it, and forgotten once an update overwrote it,
// so the same image rolled back again is news again.
namespace {
constexpr char FW_NS[] = "acp", FW_RB_KEY[] = "fwrb";
}

void AsyncConfigPortal::_noteRollback() {
    const esp_partition_t* bad = esp_ota_get_last_invalid_partition();
    Preferences p;
    if (!p.begin(FW_NS, false)) return;
    if (bad == nullptr) {
        if (p.isKey(FW_RB_KEY)) p.remove(FW_RB_KEY);
        p.end();
        return;
    }
    uint8_t sha[8] = {0}, seen[8] = {0};
    esp_app_desc_t desc;
    if (esp_ota_get_partition_description(bad, &desc) == ESP_OK)
        memcpy(sha, desc.app_elf_sha256, sizeof(sha));
    const bool known = p.getBytes(FW_RB_KEY, seen, sizeof(seen)) == sizeof(seen) &&
                       memcmp(sha, seen, sizeof(sha)) == 0;
    if (!known) {
        p.putBytes(FW_RB_KEY, sha, sizeof(sha));
        _fwJustRolledBack = true;
        logf(LogLevel::Warn, "fw",
             PSTR("the last update did not confirm and was rolled back; the other slot holds it"));
    }
    p.end();
}

// A new image is in the other slot: whatever was rolled back from there is
// gone, and a rollback of this one is news, whatever its SHA — the same
// image uploaded again and failing again included.
void AsyncConfigPortal::_forgetRollback() {
    Preferences p;
    if (!p.begin(FW_NS, false)) return;
    if (p.isKey(FW_RB_KEY)) p.remove(FW_RB_KEY);
    p.end();
}

// A deliberate request (authenticated, changing state; not Boot previous)
// confirms a pending image before its handler runs: see FirmwareConfirm.
// From the middleware, and from an upload's first chunk, which reaches its
// handler before the middleware runs.
void AsyncConfigPortal::_confirmOnRequest(AsyncWebServerRequest* req) {
    if (_fwConfirmDone) return;
    if (!_auth || strcmp(req->url().c_str(), "/revert") == 0) return;
    HttpDigestAuth::Credentials c;
    _auth->getCredentials(c);
    if (!req->authenticate(c.user, c.md5, c.realm, true)) return;
    _fwConfirmDone = true;
    if (!firmwarePending()) return;
    const bool ok = confirmFirmware();
    logf(ok ? LogLevel::Info : LogLevel::Error, "fw", ok
         ? PSTR("firmware confirmed by a request (%s)")
         : PSTR("firmware: confirming failed (%s)"), req->url().c_str());
}

void AsyncConfigPortal::_beginFirmwareConfirm() {
    _noteRollback();
    if (!firmwarePending()) { _fwConfirmDone = true; return; }
    if (_fwConfirmBy == FirmwareConfirm::Application) {
        logf(LogLevel::Info, "fw",
             PSTR("updated firmware, unconfirmed: the application confirms it after %lu s"),
             (unsigned long)_fwConfirmDelayS);
        return;
    }
    if (_fwConfirmDelayS == 0) {
        logf(LogLevel::Info, "fw", confirmFirmware()
             ? PSTR("updated firmware, confirmed") : PSTR("updated firmware: confirming failed"));
        return;
    }
    logf(LogLevel::Info, "fw",
         PSTR("updated firmware, unconfirmed: confirmed in %ld s unless the device resets; "
              "a reset before that boots the previous firmware"),
         (unsigned long)_fwConfirmDelayS);
    // One-shot, on the esp_timer task; nothing to free, it fires once.
    const esp_timer_create_args_t args = {
        .callback = [](void* arg) {
            AsyncConfigPortal* self = static_cast<AsyncConfigPortal*>(arg);
            self->_fwConfirmDone = true;
            if (!firmwarePending()) return;          // a request confirmed it
            self->logf(LogLevel::Info, "fw", confirmFirmware()
                       ? PSTR("firmware confirmed") : PSTR("firmware: confirming failed"));
        },
        .arg = this,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "fwConfirm",
        .skip_unhandled_events = true,
    };
    esp_timer_handle_t t = nullptr;
    if (esp_timer_create(&args, &t) == ESP_OK) {
        esp_timer_start_once(t, (uint64_t)_fwConfirmDelayS * 1000000ULL);
    } else {
        logf(LogLevel::Error, "fw", PSTR("confirmation timer not created; confirming now"));
        confirmFirmware();
    }
}

bool AsyncConfigPortal::confirmFirmwareWhenDue() {
    if (_fwConfirmDone || millis() < _fwConfirmDelayS * 1000UL) return false;
    _fwConfirmDone = true;   // the state is read from flash: once
    if (!firmwarePending()) return false;
    const bool ok = confirmFirmware();
    logf(ok ? LogLevel::Info : LogLevel::Error, "fw", ok
         ? PSTR("firmware confirmed after %lu s")
         : PSTR("firmware: confirming failed after %lu s; a reset boots the previous one"),
         (unsigned long)(millis() / 1000));
    return ok;
}
#else
#  if defined(ARDUINO_ARCH_ESP32)
// Said at build time, once: the bootloader is the core's, prebuilt, so the
// application cannot turn this on.
#    warning "AsyncConfigPortal: this core's sdkconfig has no CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE; an update that crashes is not rolled back"
#  endif
bool AsyncConfigPortal::firmwarePending()    { return false; }
bool AsyncConfigPortal::confirmFirmware()    { return true; }
bool AsyncConfigPortal::firmwareRolledBack() { return false; }
bool AsyncConfigPortal::confirmFirmwareWhenDue() { return false; }
void AsyncConfigPortal::_beginFirmwareConfirm() { _fwConfirmDone = true; }
void AsyncConfigPortal::_noteRollback() {}
void AsyncConfigPortal::_confirmOnRequest(AsyncWebServerRequest*) {}
void AsyncConfigPortal::_forgetRollback() {}
#endif

// -----------------------------------------------------------------------------
// Composition API
// -----------------------------------------------------------------------------

bool AsyncConfigPortal::addPage(const char* path, const char* label,
                              const char* html, AuthLevel auth, int8_t order) {
    // Serve the HTML body (optionally auth-gated).
    _server.on(path, HTTP_GET, [this, html, auth](AsyncWebServerRequest* req) {
        // Authentication first, always: a 304 is still an answer, and letting a
        // conditional request short-circuit the check would hand the page's
        // existence — and its cacheability — to anyone who guessed the URL.
        if (auth == AuthLevel::Required && !requireAuth(req)) return;
        if (cacheHit(req)) return;
        sendProgmem(req, 200, "text/html", html);
    });

    // Record a menu entry unless hidden; report registry-full to the caller.
    return _addMenuEntry(path, label, order);
}

namespace {

// Scratch buffer shared by every JSON endpoint.
//
// Why a single static buffer rather than the usual stack array or a malloc:
//
//  * Stack. The buffer has to cover the largest registered document, and
//    NetConfigComponent's /netdata scales with the configured NTP and DNS server
//    counts — kilobytes are realistic. That does not belong on the AsyncTCP
//    task stack, which every connection depends on.
//
//  * malloc. This library avoids dynamic allocation: a long-running device that
//    allocates and frees per request fragments the heap over months of uptime.
//
//  A file-scope buffer is neither: it lives in .bss, is sized at compile time,
//  costs one allocation of zero, and cannot fragment anything. Where PSRAM is
//  available and the build permits BSS in external RAM, define
//  CONFIG_PORTAL_JSON_BUF_IN_PSRAM to move it off internal RAM.
//
// Sharing one buffer is safe because ESPAsyncWebServer dispatches every handler
// from the single AsyncTCP task: handlers run one after another, never
// concurrently, and send() copies the body before the handler returns. Several
// browsers polling at once therefore interleave requests, they do not overlap
// handlers. The flag below guards that invariant rather than trusting it.
//
// Consequence for providers: the buffer is scratch space. Do not retain a
// pointer to it beyond the provider call.
//
// sendResult() builds its answers here too, so the buffer is at least as
// large as the longest answer with one of the library's own messages. That
// is below the default; providers are still held to JSON_ENDPOINT_LEN.
constexpr size_t JSON_BUF_LEN =
    AsyncConfigPortal::JSON_ENDPOINT_LEN > AsyncConfigPortal::resultJsonLen(
                                               AsyncConfigPortal::RESULT_MESSAGE_LEN)
        ? AsyncConfigPortal::JSON_ENDPOINT_LEN
        : AsyncConfigPortal::resultJsonLen(AsyncConfigPortal::RESULT_MESSAGE_LEN);
#ifdef CONFIG_PORTAL_JSON_BUF_IN_PSRAM
EXT_RAM_BSS_ATTR
#endif
char g_jsonBuf[JSON_BUF_LEN + 1];

std::atomic_flag g_jsonBusy = ATOMIC_FLAG_INIT;

}  // namespace

bool AsyncConfigPortal::addJsonEndpoint(const char* path, JsonSource source,
                                      AuthLevel auth) {
    _server.on(path, HTTP_GET,
        [this, source, auth](AsyncWebServerRequest* req) {
            if (auth == AuthLevel::Required && !requireAuth(req)) return;

            // The source owns its storage, so the shared buffer is not involved
            // and no claim is needed here.
            const char* json = source ? source() : nullptr;
            if (json) {
                req->send(200, "application/json", json);
            } else {
                req->send(500, "application/json", "{}");
            }
        });
    return true;
}

bool AsyncConfigPortal::addJsonEndpoint(const char* path, JsonSource source,
                                        JsonRelease release, AuthLevel auth) {
    _server.on(path, HTTP_GET,
        [this, source, release, auth](AsyncWebServerRequest* req) {
            if (auth == AuthLevel::Required && !requireAuth(req)) return;

            // The source keeps its buffer claimed and returns it; we stream it
            // (no String copy) and release the claim when the send completes.
            const char* json = source ? source() : nullptr;
            if (json) {
                req->send(beginStreamed(req, json, "application/json", release));
            } else {
                req->send(500, "application/json", "{}");   // source handled its own unlock
            }
        });
    return true;
}

bool AsyncConfigPortal::addJsonEndpoint(const char* path, JsonProvider provider,
                                      AuthLevel auth) {
    _server.on(path, HTTP_GET,
        [this, provider, auth](AsyncWebServerRequest* req) {
            if (auth == AuthLevel::Required && !requireAuth(req)) return;

            // Claim the shared buffer. Under the single-task invariant this can
            // never fail; if the invariant is ever broken, answering 503 turns a
            // silent data race into a visible, harmless error. test_and_set does
            // not block, so the async task is never stalled.
            if (g_jsonBusy.test_and_set(std::memory_order_acquire)) {
                req->send(503, "application/json", "{}");
                return;
            }

            // A JSON exceeding the buffer is reported as HTTP 500 rather than
            // silently truncated.
            bool ok = provider && provider(g_jsonBuf, JSON_ENDPOINT_SIZE);
            if (ok) {
                // send() copies the body into the response object, so the buffer
                // is free again as soon as this returns.
                req->send(200, "application/json", g_jsonBuf);
            } else {
                req->send(500, "application/json", "{}");
            }

            g_jsonBusy.clear(std::memory_order_release);
        });
    return true;
}

// -----------------------------------------------------------------------------
// Answers to fetch() posts
// -----------------------------------------------------------------------------

namespace {

// Sends the answer built in buf, or a bare code if it could not be built.
void sendResultIn(AsyncWebServerRequest* req, int code, const char* result, int16_t index,
                  const char* message, bool inFlash, bool restart, const char* url,
                  char* buf, size_t size) {
    const size_t n = acp_detail::buildResultJson(buf, size, result, index, message,
                                                 inFlash, restart, url);
    // send() copies the body into the response, so buf is free on return
    req->send(code, "application/json", n ? buf : "{\"result\":\"error\"}");
}

void sendResultShared(AsyncWebServerRequest* req, int code, const char* result,
                      int16_t index, const char* message, bool inFlash, bool restart,
                      const char* url) {
    // As in the JSON endpoints: under the single-task invariant this never
    // fails; if it ever did, a visible "busy" beats a data race
    if (g_jsonBusy.test_and_set(std::memory_order_acquire)) {
        req->send(503, "application/json", "{\"result\":\"busy\"}");
        return;
    }
    sendResultIn(req, code, result, index, message, inFlash, restart, url, g_jsonBuf,
                 sizeof(g_jsonBuf));
    g_jsonBusy.clear(std::memory_order_release);
}

}  // namespace

void AsyncConfigPortal::sendResult(AsyncWebServerRequest* req, int code, const char* result,
                                   int16_t index, const char* message, bool restart,
                                   const char* url) {
    sendResultShared(req, code, result, index, message, false, restart, url);
}

void AsyncConfigPortal::sendResult_P(AsyncWebServerRequest* req, int code,
                                     const char* result, int16_t index, PGM_P message,
                                     bool restart) {
    sendResultShared(req, code, result, index, message, true, restart, nullptr);
}

void AsyncConfigPortal::sendResult(AsyncWebServerRequest* req, int code, const char* result,
                                   int16_t index, const char* message, bool restart,
                                   char* buf, size_t size) {
    sendResultIn(req, code, result, index, message, false, restart, nullptr, buf, size);
}

bool AsyncConfigPortal::addPostHandler(const char* path, PostHandler handler,
                                     AuthLevel auth) {
    _server.on(path, HTTP_POST,
        [this, handler, auth](AsyncWebServerRequest* req) {
            if (auth == AuthLevel::Required && !requireAuth(req)) return;
            if (handler) handler(req);
        });
    return true;
}

bool AsyncConfigPortal::addBackupSection(const char* title,
                                            const char* backupPath,
                                            const char* restorePath,
                                            FieldProvider extraFields,
                                            int8_t order) {
    if (!title || !backupPath || !restorePath) {
        logf(LogLevel::Error, "backup",
              PSTR("section not registered: title, backup path and restore path are "
              "all required"));
        return false;
    }

    if (_backupCount >= MAX_BACKUP_SECTIONS) {
        logf(LogLevel::Error, "backup",
              PSTR("section registry full (%u); \"%s\" not registered"),
              (unsigned)MAX_BACKUP_SECTIONS, title);
        return false;
    }

    // The first section brings the page into being. Registering the route and
    // the menu entry here rather than in begin() keeps the "no sections, no
    // page" rule in one place instead of spread across two.
    if (_backupCount == 0) {
        _server.on("/backup", HTTP_GET, [this](AsyncWebServerRequest* req) {
            if (!requireAuth(req)) return;
            sendProgmem(req, 200, "text/html", CONFIG_PORTAL_BACKUP_HTML);
        });
        _server.on("/backupdata", HTTP_GET, [this](AsyncWebServerRequest* req) {
            if (!requireAuth(req)) return;
            _handleBackupData(req);
        });
        _addMenuEntry("/backup", "Backup", MENU_OTHER - 1);
    }

    BackupSection& s = _backupSections[_backupCount++];
    s.title       = title;
    s.backupPath  = backupPath;
    s.restorePath = restorePath;
    s.fields      = extraFields;
    s.order       = order;
    return true;
}

bool AsyncConfigPortal::addResetHandler(const char* what, ResetFn fn) {
    if (!what || !fn) {
        logf(LogLevel::Error, "reset",
             PSTR("handler not registered: both a name and a function are required"));
        return false;
    }
    if (_resetCount >= MAX_RESET_HANDLERS) {
        logf(LogLevel::Error, "reset",
             PSTR("handler registry full (%u): \"%s\" will NOT be erased by a "
             "factory reset"), (unsigned)MAX_RESET_HANDLERS, what);
        return false;
    }
    _resetTargets[_resetCount].what = what;
    _resetTargets[_resetCount].fn   = std::move(fn);
    _resetCount++;
    return true;
}

void AsyncConfigPortal::_handleBackupData(AsyncWebServerRequest* req) const {
    // Sorted by weight, stable for equal weights — the same insertion sort as
    // the menu, and for the same reason: N is at most MAX_BACKUP_SECTIONS.
    uint8_t idx[MAX_BACKUP_SECTIONS];
    for (uint8_t i = 0; i < _backupCount; i++) idx[i] = i;
    for (uint8_t i = 1; i < _backupCount; i++) {
        uint8_t key = idx[i];
        int8_t  kw  = _backupSections[key].order;
        int j = i - 1;
        while (j >= 0 && _backupSections[idx[j]].order > kw) {
            idx[j + 1] = idx[j];
            j--;
        }
        idx[j + 1] = key;
    }

    char json[BACKUPDATA_SIZE];
    size_t n = 0;
    n += snprintf(json + n, sizeof(json) - n, "[");

    for (uint8_t i = 0; i < _backupCount && n < sizeof(json); i++) {
        const BackupSection& s = _backupSections[idx[i]];

        // A provider that fails or does not fit yields an empty list rather
        // than a broken document — but not silently. An empty list is not a
        // cosmetic loss: if the field was there to collect a secret, the
        // restore cannot succeed without it, and the user is left with no way
        // to supply it and no idea why.
        char fields[SECTION_FIELDS_SIZE];
        fields[0] = '\0';
        if (s.fields && !s.fields(fields, sizeof(fields))) {
            fields[0] = '\0';
            logf(LogLevel::Error, "backup",
                  PSTR("section \"%s\": extra fields did not fit in %u bytes; "
                  "restore may be impossible without them"),
                  s.title, (unsigned)sizeof(fields));
        }

        n += snprintf_P(json + n, sizeof(json) - n,
                      PSTR("%s{\"title\":\"%s\",\"backup\":\"%s\",\"restore\":\"%s\","
                      "\"fields\":%s}"),
                      (i == 0) ? "" : ",",
                      s.title, s.backupPath, s.restorePath,
                      fields[0] ? fields : "[]");
    }

    if (n < sizeof(json)) n += snprintf(json + n, sizeof(json) - n, "]");
    req->send(200, "application/json", json);
}

bool AsyncConfigPortal::addUploadHandler(const char* path,
                                            PostHandler onComplete,
                                            UploadHandler onChunk,
                                            AuthLevel auth) {
    _server.on(path, HTTP_POST,
        [this, onComplete, auth](AsyncWebServerRequest* req) {
            if (auth == AuthLevel::Required && !requireAuth(req)) return;
            if (onComplete) onComplete(req);
        },
        [this, onChunk, auth](AsyncWebServerRequest* req, const String& filename,
                              size_t index, uint8_t* data, size_t len, bool final) {
            (void)filename;  // dictated by the callback signature; unused here
            // Before the middleware has run: refuse here, or the data is used
            // (the middleware logs the refusal once, at the end)
            if (!originAllowed(req, false)) return;
            if (auth == AuthLevel::Required && !requireAuth(req)) return;
            if (index == 0) _confirmOnRequest(req);   // before the data is used
            if (onChunk) onChunk(req, index, data, len, final);
        });
    return true;
}

// -----------------------------------------------------------------------------
// Project metadata
// -----------------------------------------------------------------------------

void AsyncConfigPortal::setProject(const char* name, const char* version,
                                 const char* desc, const char* year, const char* author) {
    if (name)    _projName   = name;
    if (version) _projVer    = version;
    if (desc)    _projDesc   = desc;
    if (year)    _projYear   = year;
    if (author)  _projAuthor = author;
}

// -----------------------------------------------------------------------------
// Auth helper
// -----------------------------------------------------------------------------

#if ACP_DETAIL_LOW_HEAP_GUARD
uint32_t AsyncConfigPortal::_largestFreeBlock() {
#if defined(ARDUINO_ARCH_ESP8266)
    return ESP.getMaxFreeBlockSize();
#else
    return ESP.getMaxAllocHeap();
#endif
}

/// The 503, and a line in the log at most every ten seconds: a page load that
/// meets a short heap sends several requests, and logging each would only
/// spend more of what is short. A page the browser navigated to gets a line
/// that reloads it, since nothing else would; a script's request gets nothing,
/// since getJSON() retries it.
void AsyncConfigPortal::_refuseLowHeap(AsyncWebServerRequest* req, bool fromScript) {
    _lowHeapRefused++;
    const uint32_t now = millis();
    if (now - _lowHeapLoggedMs >= 10000) {
        logf(LogLevel::Warn, "web",
             PSTR("short of memory (largest block %lu B): %lu request(s) answered 503"),
             (unsigned long)_largestFreeBlock(), (unsigned long)_lowHeapRefused);
        _lowHeapLoggedMs = now;
        _lowHeapRefused  = 0;
    }
    const AsyncWebHeader* a = fromScript ? nullptr : req->getHeader("Accept");
    if (a && a->value().indexOf("text/html") >= 0) {
        sendProgmem(req, 503, "text/html",
                    PSTR("<!DOCTYPE html><meta http-equiv=\"refresh\" content=\"1\">"
                         "<p>The device is busy. Retrying...</p>"));
    } else {
        req->send(503);
    }
}
#endif

bool AsyncConfigPortal::_changesState(AsyncWebServerRequest* req) {
    const WebRequestMethod m = (WebRequestMethod)req->method();
    return m != HTTP_GET && m != HTTP_HEAD && m != HTTP_OPTIONS;
}

bool AsyncConfigPortal::originAllowed(AsyncWebServerRequest* req, bool log) const {
    if (_originCheck == OriginCheck::Off) return true;
    const AsyncWebHeader* o = req->getHeader("Origin");
    const AsyncWebHeader* r = req->getHeader("Referer");
    // host(): the server keeps the Host header there, parsed
    const acp_detail::OriginVerdict v = acp_detail::checkOrigin(
        o ? o->value().c_str() : nullptr,
        r ? r->value().c_str() : nullptr,
        req->host().c_str());
    if (v == acp_detail::OriginVerdict::Match) return true;
    if (v == acp_detail::OriginVerdict::Missing && _originCheck == OriginCheck::Lenient)
        return true;
    if (log) {
        logf(LogLevel::Warn, "web", PSTR("%s %s refused: %s"),
             req->methodToString(), req->url().c_str(),
             v == acp_detail::OriginVerdict::Missing ? "no Origin or Referer"
                                                     : "cross-site request");
    }
    return false;
}

bool AsyncConfigPortal::requireAuth(AsyncWebServerRequest* req) const {
    if (!_auth) {
        logf(LogLevel::Error, "auth",
              PSTR("request refused: no auth store — begin() has not run"));
        return false;
    }

    HttpDigestAuth::Credentials c;
    _auth->getCredentials(c);
    if (!req->authenticate(c.user, c.md5, c.realm, true)) {
        req->requestAuthentication(c.realm, true);
        return false;
    }
    return true;
}

// -----------------------------------------------------------------------------
// Menu registry
// -----------------------------------------------------------------------------

bool AsyncConfigPortal::_addMenuEntry(const char* path, const char* label,
                                    int8_t order) {
    if (order == MENU_HIDDEN) return true;        // not a menu item — still ok
        if (_pageCount >= MAX_PAGES) {
        // Otherwise the page simply is not in the menu, with nothing anywhere
        // to say why — the same silent loss as a dropped profile.
        logf(LogLevel::Error, "web",
              PSTR("menu full (%u entries): \"%s\" will not appear; raise MAX_PAGES"),
              (unsigned)MAX_PAGES, label ? label : path);
        return false;
    }


    _pages[_pageCount].path  = path;
    _pages[_pageCount].label = label;
    _pages[_pageCount].order = order;
    _pageCount++;
    return true;
}

// -----------------------------------------------------------------------------
// Logging
// -----------------------------------------------------------------------------
//
// Routes through the optional LogFn set via setLogger(). If none is set, the
// server is silent — it never assumes a configured Serial, so it is safe to
// reuse in projects that own the serial port differently (or not at all).
// This is the one implementation behind logf(), vlogf() and logf().
void AsyncConfigPortal::vlogf(LogLevel level, const char* tag,
                                 const char* fmt, va_list ap) const {
    if (!_log) return;
    char line[LOG_SIZE];
    vsnprintf_P(line, sizeof(line), fmt, ap);
#if defined(ARDUINO_ARCH_ESP8266)
    if (!can_yield() && _deferLog(level, tag, line)) return;
#endif
    _log(level, tag, line);
}

#if defined(ARDUINO_ARCH_ESP8266)
/// Lines waiting for the cont context. Grows in the system context and shrinks
/// in cont, which never interrupt each other mid-statement, so a plain counter
/// is enough (and the toolchain has no atomic read-modify-write anyway).
static uint8_t s_logDeferred = 0;

/**
 * @brief Hands a line logged in the system context to the cont context.
 *
 * The copy is on the heap for the few milliseconds until loop() comes round,
 * and no more than CONFIG_PORTAL_LOG_DEFER_MAX at a time: a short-lived small
 * block, which a best-fit allocator places in a small hole, and frees before
 * anything long-lived can settle beside it. When it cannot be queued the
 * caller logs at once, as before.
 */
bool AsyncConfigPortal::_deferLog(LogLevel level, const char* tag,
                                  const char* line) const {
    if (s_logDeferred >= CONFIG_PORTAL_LOG_DEFER_MAX) return false;
    const size_t n = strlen(line) + 1;
    char* copy = static_cast<char*>(malloc(n));
    if (!copy) return false;
    memcpy(copy, line, n);
    s_logDeferred++;
    const AsyncConfigPortal* self = this;
    if (!schedule_function([self, level, tag, copy]() {
            if (self->_log) self->_log(level, tag, copy);
            free(copy);
            s_logDeferred--;
        })) {
        s_logDeferred--;
        free(copy);
        return false;
    }
    return true;
}
#endif

// The varargs form must route through vlogf(): C++ gives no way to pass "..."
// on to another variadic function, so va_list is the only channel. A shim that
// simply calls another variadic function drops every argument and leaves
// vsnprintf reading operands nobody ever pushed.
void AsyncConfigPortal::logf(LogLevel level, const char* tag,
                                const char* fmt, ...) const {
    va_list ap;
    va_start(ap, fmt);
    vlogf(level, tag, fmt, ap);
    va_end(ap);
}

// -----------------------------------------------------------------------------
// System routes
// -----------------------------------------------------------------------------

void AsyncConfigPortal::_registerSystemRoutes() {
    // Shared CSS.
    _server.on("/css", HTTP_GET, [this](AsyncWebServerRequest* req) {
        if (cacheHit(req)) return;
        // Both come from members, not macros: this file is a separate
        // translation unit, so a stylesheet named in a sketch is not visible
        // here. The supplement, if any, follows the sheet — later rules win, so
        // overriding a variable needs no copy of the original.
        sendProgmem(req, 200, "text/css",
                    _css ? _css : CONFIG_PORTAL_CSS, _cssExtra);
    });

    // Shared JavaScript (menu, project, auth-state helpers). Browser-cached,
    // so pages include it via <script src="/common.js"> instead of inlining.
    _server.on("/common.js", HTTP_GET, [](AsyncWebServerRequest* req) {
        if (cacheHit(req)) return;
        sendProgmem(req, 200, "application/javascript", CONFIG_PORTAL_COMMON_JS);
    });

    // Field toolkit (validation engine + row builders). Only form pages need it,
    // so it is a separate script rather than part of /common.js. A standalone
    // portal can reuse this same asset without the runtime.
    _server.on("/fields.js", HTTP_GET, [](AsyncWebServerRequest* req) {
        if (cacheHit(req)) return;
        sendProgmem(req, 200, "application/javascript", CONFIG_PORTAL_FIELDS_JS);
    });

    // Favicon: deliberate placeholder. Returns 204 No Content so browsers get
    // a clean answer (no 404 noise) without embedding a binary icon. Projects
    // that want a real favicon can register their own /favicon.ico route.
    _server.on("/favicon.ico", HTTP_GET, [this](AsyncWebServerRequest* req) {
        if (!_favicon) { req->send(204); return; }   // nothing set: stay quiet
        if (cacheHit(req)) return;
        sendProgmem(req, 200, _faviconType, _favicon, _faviconLen);
    });

    // Dynamic menu (ordered by weight).
    // Cacheable for the same reason the stylesheet is: the menu is assembled
    // from the pages registered during setup and does not change afterwards, so
    // a firmware version identifies it exactly. Worth doing because it is not
    // the size of the reply that costs — every page load fetches this one, and
    // on ESP8266 a concurrent request costs a request object, a response object
    // and a chunk buffer whatever it returns.
    _server.on("/menu", HTTP_GET, [this](AsyncWebServerRequest* req) {
        if (cacheHit(req)) return;
        _handleMenu(req);
    });

    // Project metadata.
    // Compile-time constants, so the same argument applies with even less doubt.
    _server.on("/project", HTTP_GET, [this](AsyncWebServerRequest* req) {
        if (cacheHit(req)) return;
        _handleProject(req);
    });

    // Default Status data (system info; subclass may override statusJson()).
    _server.on("/statusdata", HTTP_GET, [this](AsyncWebServerRequest* req) {
        _handleStatusData(req);
    });

    // Auth probe — used by pages to show/hide the Logout link.
    _server.on("/chkauth", HTTP_GET, [this](AsyncWebServerRequest* req) {
        HttpDigestAuth::Credentials c;
        if (_auth) _auth->getCredentials(c);
        if (_auth && !req->authenticate(c.user, c.md5, c.realm, true)) {
            req->send(403, "text/plain", "");
        } else {
            req->send(200, "text/plain", "");
        }
    });

    // Logout — forces re-authentication then redirects (page handles the JS).
    _server.on("/logout", HTTP_GET, [](AsyncWebServerRequest* req) {
        req->requestAuthentication();
        sendProgmem(req, 200, "text/html", CONFIG_PORTAL_LOGOUT_HTML);
    });

    // Unknown paths.
    _server.onNotFound([](AsyncWebServerRequest* req) {
        sendProgmem(req, 404, "text/html", CONFIG_PORTAL_NOTFOUND_HTML);
    });
}

void AsyncConfigPortal::_handleMenu(AsyncWebServerRequest* req) const {
    // Build an index array sorted by weight (stable: equal weights keep
    // registration order). Small N (<= MAX_PAGES), so insertion sort is fine.
    uint8_t idx[MAX_PAGES];
    for (uint8_t i = 0; i < _pageCount; i++) idx[i] = i;

    for (uint8_t i = 1; i < _pageCount; i++) {
        uint8_t key = idx[i];
        int8_t  kw  = _pages[key].order;
        int j = i - 1;
        while (j >= 0 && _pages[idx[j]].order > kw) {
            idx[j + 1] = idx[j];
            j--;
        }
        idx[j + 1] = key;
    }

    // Emit a JSON array: [{"path":"/","label":"Status"}, ...]
    char json[MENU_SIZE];
    size_t n = 0;
    n += snprintf(json + n, sizeof(json) - n, "[");
    for (uint8_t i = 0; i < _pageCount && n < sizeof(json); i++) {
        const PageEntry& p = _pages[idx[i]];
        n += snprintf_P(json + n, sizeof(json) - n,
                      PSTR("%s{\"path\":\"%s\",\"label\":\"%s\"}"),
                      (i == 0) ? "" : ",",
                      p.path ? p.path : "",
                      p.label ? p.label : "");
    }
    if (n < sizeof(json)) n += snprintf(json + n, sizeof(json) - n, "]");

    AsyncWebServerResponse* r = req->beginResponse(200, "application/json", json);
    addCacheHeaders(r);
    req->send(r);
}

void AsyncConfigPortal::_handleProject(AsyncWebServerRequest* req) const {
    char json[PROJECT_SIZE];
    snprintf_P(json, sizeof(json),
        PSTR("{\"project_name\":\"%s\",\"project_ver\":\"%s\","
        "\"project_desc\":\"%s\",\"project_year\":\"%s\",\"author\":\"%s\"}"),
        _projName, _projVer, _projDesc, _projYear, _projAuthor);
    AsyncWebServerResponse* r = req->beginResponse(200, "application/json", json);
    addCacheHeaders(r);
    req->send(r);
}

void AsyncConfigPortal::_handleStatusData(AsyncWebServerRequest* req) const {
    char json[STATUS_SIZE];
    if (statusJson(json, sizeof(json))) {
        req->send(200, "application/json", json);
    } else {
        req->send(500, "application/json", "{}");
    }
}

// -----------------------------------------------------------------------------
// Deferred restart
// -----------------------------------------------------------------------------
//
// Reboots after a short delay rather than inside the async request handler.
// Calling ESP.restart() directly in a handler tears down the TCP connection
// before the HTTP response is flushed, which the browser sees as a timeout.
// The delay lets the reply go out first. ESP32 uses a short-lived task on the
// caller's core; ESP8266 (no FreeRTOS) uses a one-shot Ticker.

void AsyncConfigPortal::_scheduleRestart(RestartReason reason) {
    // One restart: a second request in the flush window (a double click, two
    // tabs) would otherwise run the callback twice. A load and a store rather
    // than exchange(): the xtensa-lx106 toolchain ships no libatomic, and every
    // caller is a request handler, which all run in one context (the AsyncTCP
    // task on ESP32, SYS on ESP8266), so no two can interleave here.
    if (_restartScheduled.load()) return;
    _restartScheduled.store(true);
    _restartReason = reason;
#if defined(ARDUINO_ARCH_ESP32)
    // ESP32: a short-lived task on the caller's core, so the flush delay does not
    // block the async handler. Its stack is sized for the callback as well.
    BaseType_t core = xTaskGetCoreID(nullptr);
    xTaskCreatePinnedToCore(
        [](void* self) {
            vTaskDelay(pdMS_TO_TICKS(CONFIG_PORTAL_RESTART_DELAY_MS)); // let the HTTP response flush
            static_cast<AsyncConfigPortal*>(self)->_restartNow();
        },
        "cfgRestart", CONFIG_PORTAL_RESTART_STACK, this, 1, nullptr, core);
#elif defined(ARDUINO_ARCH_ESP8266)
    // ESP8266 has no FreeRTOS: a one-shot Ticker fires the restart off the async
    // handler after the same flush delay.
    //
    // The Ticker runs in the SYS context, and ESP.restart() called from there
    // does not stop the cont task: the SDK begins tearing the network stack down
    // while loop() carries on using it. An application that polls its network
    // layer every pass — as NetworkManager does — then reaches a netif the
    // restart has already freed, and the reboot ends in a LoadProhibited
    // exception instead of a clean one:
    //
    //     netif_remove <- eagle_lwip_if_free <- wifi_station_disconnect
    //                  <- WiFi.disconnect() <- adapter stop <- loop()
    //
    // schedule_function() queues the call for the cont context, so it runs
    // between two loop() passes with nothing else in flight. The delay still
    // belongs to the Ticker: the response has to flush first. The callback
    // runs there too, which on this platform makes it safe for anything.
    _restartTicker.once_ms(CONFIG_PORTAL_RESTART_DELAY_MS, [this]() {
        schedule_function([this]() { _restartNow(); });
    });
#endif
}

void AsyncConfigPortal::_restartNow() {
    if (_onBeforeRestart) _onBeforeRestart(_restartReason);
    ESP.restart();
}


// -----------------------------------------------------------------------------
// Built-in Other page: OTA / restart / factory reset / password / backup
// -----------------------------------------------------------------------------

void AsyncConfigPortal::_registerOtherPage() {
    // The page itself.
    addPage("/misc", "Other", CONFIG_PORTAL_OTHER_HTML,
            AuthLevel::Required, MENU_OTHER);

    // Auth data (username only) for the page to display.
    _server.on("/authdata", HTTP_GET, [this](AsyncWebServerRequest* req) {
        if (!requireAuth(req)) return;
        char json[HttpDigestAuth::JSON_LEN + 1];
        if (_auth && _auth->toJson(json, sizeof(json))) {
            req->send(200, "application/json", json);
        } else {
            req->send(500, "application/json", "{}");
        }
    });

    // Password change.
    _server.on("/misc", HTTP_POST, [this](AsyncWebServerRequest* req) {
        if (!requireAuth(req)) return;
        if (!_auth) { req->send(500); return; }

        HttpDigestAuth::Credentials c;
        _auth->getCredentials(c);
        // String-free reads straight into the credential buffers.
        postVal(req, "user", c.user, HttpDigestAuth::MAX_USER_SIZE);
        postVal(req, "pw",   c.pw,   HttpDigestAuth::MAX_PASSWORD_SIZE);
        _auth->setCredentials(c);
        _auth->save();
        sendResult(req, 200, "ok");   // the page signs out and in again
    });

    // Firmware state, for the page: whether the running image is still an
    // unconfirmed update, and whether the other slot holds a bootable image.
    _server.on("/firmware", HTTP_GET, [this](AsyncWebServerRequest* req) {
        if (!requireAuth(req)) return;
#if CONFIG_PORTAL_HOSTED_OTA
        // The object below, then the hosted one written over its closing brace.
        char json[96 + HOSTED_JSON_LEN];
#else
        char json[96];
#endif
#if defined(ARDUINO_ARCH_ESP32)
        const esp_partition_t* other = esp_ota_get_next_update_partition(nullptr);
        esp_ota_img_states_t st;
        const bool haveOther = other != nullptr &&
            esp_ota_get_state_partition(other, &st) == ESP_OK &&
            st != ESP_OTA_IMG_UNDEFINED;   // never written, or erased
        snprintf(json, sizeof(json),
                 "{\"supported\":%d,\"pending\":%d,\"other\":%d,\"rolled_back\":%d}",
#  if defined(CONFIG_APP_ROLLBACK_ENABLE)
                 1,
#  else
                 0,
#  endif
                 firmwarePending() ? 1 : 0, haveOther ? 1 : 0, firmwareRolledBack() ? 1 : 0);
#else
        snprintf(json, sizeof(json),
                 "{\"supported\":0,\"pending\":0,\"other\":0,\"rolled_back\":0}");
#endif
#if CONFIG_PORTAL_HOSTED_OTA
        // Written over the closing brace of the object above, and closing it
        // again; if it does not fit, the brace goes back and the page simply
        // shows no co-processor section.
        const size_t n = strlen(json);
        if (n > 0 && json[n - 1] == '}' &&
            !_hostedJson(json + n - 1, sizeof(json) - (n - 1))) {
            json[n - 1] = '}';
            json[n]     = '\0';
        }
#endif
        req->send(200, "application/json", json);
    });

    // Boot the other slot: the firmware before the last update. It starts
    // as an unconfirmed update itself, so a bad one is rolled back again.
    _server.on("/revert", HTTP_POST, [this](AsyncWebServerRequest* req) {
        if (!requireAuth(req)) return;
#if defined(ARDUINO_ARCH_ESP32)
        const esp_partition_t* other = esp_ota_get_next_update_partition(nullptr);
        if (other == nullptr || esp_ota_set_boot_partition(other) != ESP_OK) {
            sendResult_P(req, 400, "no_firmware", -1,
                PSTR("The other slot holds no bootable firmware. Nothing was changed."));
            return;
        }
        logf(LogLevel::Warn, "fw", PSTR("booting the other slot (%s) on request"), other->label);
        sendResult(req, 200, "ok", -1, nullptr, true);   // the page waits for it
        _scheduleRestart(RestartReason::Revert);
#else
        sendResult_P(req, 400, "no_firmware", -1, PSTR("Not available on this platform."));
#endif
    });

    // Restart.
    _server.on("/restart", HTTP_POST, [this](AsyncWebServerRequest* req) {
        if (!requireAuth(req)) return;
        sendResult(req, 200, "ok", -1, nullptr, true);   // the page waits for it
        // Reboot from a short-lived task so the response flushes first (see the
        // OTA handler for the rationale).
        _scheduleRestart(RestartReason::Request);
    });

    // Factory reset: erase every registered target, then the credentials, then
    // reboot.
    //
    // Credentials go last and are cleared rather than rewritten: the base does
    // not know what "default" means for this project — the application does,
    // and the boot pattern the examples use,
    //
    //     if (!auth.restore()) { auth.setCredentials(...); auth.save(); }
    //
    // puts the documented defaults back on the next start. Clearing them is
    // deliberate: a forgotten password is one of the main reasons anyone
    // reaches for a factory reset, and a reset that preserves it does half its
    // job. The route is behind auth, so this is not an escalation — but it does
    // mean an authenticated user can return the device to default credentials,
    // which belongs in the documentation.
    //
    // A failing target does not stop the sequence. Every handler runs and the
    // device restarts either way: half-erased but still running, with no signal
    // that anything went wrong, is the worse of the two states.
    _server.on("/factoryreset", HTTP_POST, [this](AsyncWebServerRequest* req) {
        if (!requireAuth(req)) return;

        uint8_t failed = 0;
        for (uint8_t i = 0; i < _resetCount; i++) {
            if (_resetTargets[i].fn && _resetTargets[i].fn()) continue;
            failed++;
            logf(LogLevel::Error, "reset", PSTR("\"%s\" could not be erased"),
                 _resetTargets[i].what);
        }

        if (_auth && !_auth->clear()) {
            failed++;
            logf(LogLevel::Error, "reset", PSTR("credentials could not be erased"));
        }

        logf(failed ? LogLevel::Warn : LogLevel::Info, "reset",
             "factory reset done, %u of %u target(s) failed; restarting",
             (unsigned)failed, (unsigned)(_resetCount + 1));

        sendProgmem(req, 200, "text/html", CONFIG_PORTAL_FACTORYRESET_HTML);
        _scheduleRestart(RestartReason::FactoryReset);
    });

#if CONFIG_PORTAL_HOSTED_OTA
    _registerHostedRoutes();
#endif

    // OTA firmware update: upload handler + completion handler.
    _server.on("/update", HTTP_POST,
        // onRequest: fires after the upload completes.
        [this](AsyncWebServerRequest* req) {
            if (!requireAuth(req)) return;
#if CONFIG_PORTAL_HOSTED_OTA
            if (_otaBusy) {
                _otaBusy = false;
                sendResult_P(req, 409, "busy", -1,
                    PSTR("A co-processor update is running. Nothing was changed."));
                return;
            }
#endif
            // A marker mismatch is reported distinctly from a flash error.
            if (_otaReject) {
                sendResult_P(req, 400, "fw_mismatch", -1,
                    PSTR("This firmware is not for this device. Nothing was changed."));
                _otaReject = false;
                return;
            }
            if (_otaCrcBad) {
                sendResult_P(req, 400, "bad_checksum", -1, _otaCrcBad == OTA_CRC_STREAM
                    ? PSTR("The file arrived damaged (CRC mismatch). Nothing was changed.")
                    : PSTR("The firmware was written to flash damaged (CRC mismatch). Nothing was changed."));
                _otaCrcBad = 0;
                return;
            }
            bool ok = !Update.hasError();
            // The page shows this message, so the check reports itself: what was
            // verified and against which CRC, or that nothing was (a script, or
            // a page cached from before the check).
            char msg[80];
            if (_otaVerified)
                snprintf_P(msg, sizeof(msg), PSTR("Firmware written and verified in flash (CRC %08lx)"),
                           (unsigned long)_otaCrcWant);
            else
                snprintf_P(msg, sizeof(msg), PSTR("Firmware written, not verified: no CRC was sent"));
            if (ok) sendResult(req, 200, "ok", -1, msg, true);   // the page waits
            else    sendResult_P(req, 400, "bad_file", -1,
                        PSTR("Malformed or incomplete file. Nothing was changed."));
            // Restart from a short-lived task, not here: calling ESP.restart()
            // inside the async handler cuts the TCP connection before the reply
            // is fully flushed, which the browser sees as a timeout. The task
            // waits long enough for the response to be sent, then reboots.
            if (ok) _scheduleRestart(RestartReason::Firmware);
        },
        // onUpload: fires for each chunk.
        [this](AsyncWebServerRequest* req, const String& filename, size_t index,
               uint8_t* data, size_t len, bool final) {
            (void)filename;  // dictated by the callback signature; unused here
            // Before the middleware has run: a refused upload writes nothing
            // (the middleware logs the refusal once, at the end)
            if (!originAllowed(req, false)) return;
            if (!requireAuth(req)) return;

#if CONFIG_PORTAL_HOSTED_OTA
            // One update at a time: not while the co-processor is being written.
            if (index == 0) {
                const HState hs = (HState)_hState.load();
                _otaBusy = hs != HState::Idle && hs != HState::Failed;
            }
            if (_otaBusy) return;
#endif
            if (index == 0) {
                // The identity marker lives in the image's .rodata, which can be
                // well past the first chunk, so we can't validate up-front. We
                // write to the (inactive) OTA partition while scanning every
                // chunk for the marker, and only finalize (making the image
                // bootable) if a matching marker was seen. A wrong/missing
                // marker → the update is aborted, leaving the running firmware
                // intact (ESP32: Update.abort(); ESP8266: Update.end(false)).
                _otaMarkerFound = false;
                _otaMarkerMatch = false;
                _otaTailLen     = 0;
                // The CRC the page computed over the file. Absent from a page
                // cached before this version: the upload then goes through
                // unchecked, as before, and says so in the log.
                _otaCrc      = acp_detail::IMAGE_CRC_INIT;
                _otaLen      = 0;
                _otaCrcBad   = 0;
                _otaVerified = false;
                _otaCrcGiven = false;
                if (const AsyncWebHeader* h = req->getHeader("X-Image-CRC32")) {
                    const char* v = h->value().c_str();
                    char* end = nullptr;
                    _otaCrcWant  = (uint32_t)strtoul(v, &end, 16);
                    _otaCrcGiven = end && end != v && *end == '\0';
                }
                if (!_otaCrcGiven)
                    logf(LogLevel::Warn, "ota", PSTR("no image CRC sent: not checked"));
                // esp_ota_begin() refuses while the running image is pending
                // (ESP_ERR_OTA_ROLLBACK_INVALID_STATE); this request is
                // deliberate, so it confirms it, as the middleware would
                // only after the upload.
                _confirmOnRequest(req);
#if defined(ARDUINO_ARCH_ESP8266)
                Update.runAsync(true);   // required for the async server on ESP8266
#endif
                if (!Update.begin((ESP.getFreeSketchSpace() - 0x1000) & 0xFFFFF000)) {
                    logf(LogLevel::Error, "ota", PSTR("begin failed: %s"), ACP_UPDATE_ERR);
                } else {
                    // So that a log read later shows an update was tried, not
                    // only how it ended — an upload that dies halfway logs no
                    // verdict at all.
                    logf(LogLevel::Info, "ota", PSTR("upload started, request %u bytes"),
                         (unsigned)req->contentLength());
                }
            }

            // Scan for a marker that matches the running firmware, and scan ON
            // past one that does not: an image may carry stray magic bytes —
            // the comparison constant of a scanner built before 0.18.3 is
            // exactly that — and whichever the linker placed first would
            // otherwise shadow the real marker (2026-11-04: every OTA of such
            // an image refused with "wrong project (project= board=)"). Each
            // candidate is logged; the verdict at the end is the best seen.
            // A marker straddling a chunk boundary is caught by scanning the
            // joined [kept tail][start of this chunk] region first.
            if (!_otaMarkerMatch) {
                FirmwareMarker fm;
                if (_otaTailLen > 0) {
                    uint8_t join[OTA_TAIL_KEEP + sizeof(FirmwareMarker)];
                    size_t head = (len < sizeof(FirmwareMarker))
                                ? len : sizeof(FirmwareMarker);
                    memcpy(join, _otaTail, _otaTailLen);
                    memcpy(join + _otaTailLen, data, head);
                    size_t at = 0;
                    while (!_otaMarkerMatch &&
                           fwMarkerFindFrom(join, _otaTailLen + head, at, fm)) {
                        _otaMarkerFound = true;
                        FwMatch m = fwMarkerCheck(fm);
                        _otaMarkerMatch = (m == FwMatch::Ok);
                        logf(LogLevel::Info, "ota", PSTR("marker (boundary): %s"), fwMatchStr(m));
                        at += 1;
                    }
                }
                size_t at = 0;
                while (!_otaMarkerMatch && fwMarkerFindFrom(data, len, at, fm)) {
                    _otaMarkerFound = true;
                    FwMatch m = fwMarkerCheck(fm);
                    _otaMarkerMatch = (m == FwMatch::Ok);
                    logf(LogLevel::Info, "ota", PSTR("marker: %s (project=%s board=%s)"),
                          fwMatchStr(m), fm.project, fm.board);
                    at += 1;
                }
                // Keep the tail of this chunk for the next boundary check.
                if (!_otaMarkerMatch) {
                    size_t keep = (len < OTA_TAIL_KEEP) ? len : OTA_TAIL_KEEP;
                    memcpy(_otaTail, data + (len - keep), keep);
                    _otaTailLen = keep;
                }
            }

            // Over the bytes as they arrived, before the updater touches them.
            if (index == 0 && len > 2) _otaHead2 = data[2];
            _otaCrc = acp_detail::imageCrcUpdate(_otaCrc, data, len);
            _otaLen = index + len;

            if (!Update.hasError()) {
                if (Update.write(data, len) != len)
                    logf(LogLevel::Error, "ota", PSTR("write failed: %s"), ACP_UPDATE_ERR);
            }

            if (final) {
                // Finalize only if a matching marker was found in the stream.
                if (!_otaMarkerFound || !_otaMarkerMatch) {
                    logf(LogLevel::Warn,  "ota", PSTR("rejected: no matching marker — aborting"));
#if defined(ARDUINO_ARCH_ESP32)
                    Update.abort();          // inactive partition never activated
#elif defined(ARDUINO_ARCH_ESP8266)
                    // ESP8266 has no abort(). begin() was sized to the whole free
                    // sketch space, so the image is never "finished"; end(false)
                    // therefore resets it without writing the eboot command, and
                    // the running firmware stays.
                    Update.end(false);
#endif
                    _otaReject = true;
                    return;
                }
                // Damaged on the way: the same abort as a wrong marker.
                if (_otaCrcGiven &&
                    acp_detail::imageCrcFinal(_otaCrc) != _otaCrcWant) {
                    logf(LogLevel::Error, "ota", PSTR("rejected: CRC %08lx, page sent %08lx"),
                         (unsigned long)acp_detail::imageCrcFinal(_otaCrc),
                         (unsigned long)_otaCrcWant);
#if defined(ARDUINO_ARCH_ESP32)
                    Update.abort();
#elif defined(ARDUINO_ARCH_ESP8266)
                    Update.end(false);
#endif
                    _otaCrcBad = OTA_CRC_STREAM;
                    return;
                }
                if (Update.end(true)) {
                    // Damaged in flash: end() has already made the image the
                    // one to boot, so _otaVerifyWritten() takes that back.
                    if (_otaCrcGiven && !_otaVerifyWritten()) {
                        _otaCrcBad = OTA_CRC_FLASH;
                        return;
                    }
                    _otaVerified = _otaCrcGiven;
                    logf(LogLevel::Info,  "ota", PSTR("success, %u bytes%s"), (unsigned)(index + len),
                         _otaCrcGiven ? " (CRC verified in flash)" : "");
                    _forgetRollback();
                } else {
                    logf(LogLevel::Error, "ota", PSTR("end failed: %s"), ACP_UPDATE_ERR);
                }
            }
        });
}

// -----------------------------------------------------------------------------
// OTA: read the written image back
// -----------------------------------------------------------------------------

/**
 * Reads the image just written back from flash and checks its CRC against the
 * one the page sent. The stream was already checked; this catches what the
 * stream cannot — a write that went wrong, or RAM that changed the data between
 * the check and the write. On a mismatch the image stops being the one to
 * boot, so the running firmware stays.
 *
 * ESP8266: the updater has left an eboot command in RTC memory to copy the
 * image into place at the next boot; it names where the image starts. Its
 * length can be shorter than what arrived (a signed image leaves the signature
 * out), so the readback covers what arrived, all of which was written there.
 * The updater also rewrites header byte 2 (flash mode) to the running one, so
 * that byte is taken as sent. Clearing the command cancels the copy. This is
 * the platform the check is for: nothing else here looks at the content.
 *
 * ESP32: end() has made the new partition the boot one; setting the running
 * one back cancels it. The core already verifies the SHA-256 that the build
 * appends to the image before it switches, so here the check only repeats it,
 * and also covers an image built without one.
 */
bool AsyncConfigPortal::_otaVerifyWritten() {
    uint32_t crc = acp_detail::IMAGE_CRC_INIT;
    uint32_t buf[64];                                   // 4-byte aligned reads
    const uint8_t* b = reinterpret_cast<const uint8_t*>(buf);
    bool readOk = true;

#if defined(ARDUINO_ARCH_ESP8266)
    eboot_command cmd;
    if (eboot_command_read(&cmd) != 0 || cmd.action != ACTION_COPY_RAW ||
        cmd.args[2] > _otaLen) {
        logf(LogLevel::Error, "ota", PSTR("rejected: no image to verify"));
        eboot_command_clear();
        return false;
    }
    const uint32_t base = cmd.args[0];
    for (uint32_t off = 0; off < _otaLen && readOk; off += sizeof(buf)) {
        uint32_t n = _otaLen - off;
        if (n > sizeof(buf)) n = sizeof(buf);
        readOk = ESP.flashRead(base + off, buf, (n + 3) & ~3u);
        if (off == 0 && n > 2) reinterpret_cast<uint8_t*>(buf)[2] = _otaHead2;
        crc = acp_detail::imageCrcUpdate(crc, b, n);
    }
#elif defined(ARDUINO_ARCH_ESP32)
    const esp_partition_t* next = esp_ota_get_boot_partition();
    const esp_partition_t* run  = esp_ota_get_running_partition();
    if (!next || next == run) {
        logf(LogLevel::Error, "ota", PSTR("rejected: no image to verify"));
        return false;
    }
    for (uint32_t off = 0; off < _otaLen && readOk; off += sizeof(buf)) {
        uint32_t n = _otaLen - off;
        if (n > sizeof(buf)) n = sizeof(buf);
        readOk = esp_partition_read(next, off, buf, n) == ESP_OK;
        crc = acp_detail::imageCrcUpdate(crc, b, n);
    }
#endif

    crc = acp_detail::imageCrcFinal(crc);
    if (readOk && crc == _otaCrcWant) return true;

    logf(LogLevel::Error, "ota", PSTR("rejected: written image CRC %08lx, page sent %08lx%s"),
         (unsigned long)crc, (unsigned long)_otaCrcWant, readOk ? "" : " (read failed)");
#if defined(ARDUINO_ARCH_ESP8266)
    eboot_command_clear();
#elif defined(ARDUINO_ARCH_ESP32)
    esp_ota_set_boot_partition(run);
#endif
    return false;
}

// -----------------------------------------------------------------------------
// Default (overridable) Status page
// -----------------------------------------------------------------------------

const char* AsyncConfigPortal::statusPageHtml() const {
    // Generic system-info page. Subclasses override for project-specific status.
    return CONFIG_PORTAL_STATUS_HTML;
}

void AsyncConfigPortal::systemStats(SystemStats& out) {
    out = SystemStats{};
    out.uptimeS = millis() / 1000UL;
#if defined(ARDUINO_ARCH_ESP32)
    switch (esp_reset_reason()) {
        case ESP_RST_POWERON:  out.resetReason = "poweron";  break;
        case ESP_RST_SW:       out.resetReason = "software"; break;
        case ESP_RST_PANIC:    out.resetReason = "panic";    break;
        case ESP_RST_INT_WDT:
        case ESP_RST_TASK_WDT:
        case ESP_RST_WDT:      out.resetReason = "watchdog"; break;
        case ESP_RST_BROWNOUT: out.resetReason = "brownout"; break;
        case ESP_RST_DEEPSLEEP:out.resetReason = "deepsleep";break;
        default: break;
    }
#elif defined(ARDUINO_ARCH_ESP8266)
    switch (ESP.getResetInfoPtr()->reason) {
        case REASON_DEFAULT_RST:
        case REASON_EXT_SYS_RST:      out.resetReason = "poweron";   break;
        case REASON_SOFT_RESTART:     out.resetReason = "software";  break;
        case REASON_EXCEPTION_RST:    out.resetReason = "panic";     break;
        case REASON_WDT_RST:
        case REASON_SOFT_WDT_RST:     out.resetReason = "watchdog";  break;
        case REASON_DEEP_SLEEP_AWAKE: out.resetReason = "deepsleep"; break;
        default: break;
    }
#endif

    // Heap health, including a fragmentation indicator for long-running /
    // industrial deployments: even when free heap is ample, the largest
    // contiguous block (max_alloc) can shrink as the async web stack allocates
    // and frees. frag_pct = 100 * (1 - maxAlloc/free) — rising over time, at
    // comparable load, is the signal to watch.
    //
    // Only at comparable load: the divisor is free heap, so releasing memory
    // raises the percentage without the largest block having moved. A reading
    // taken at rest can look worse than one taken just after a page load while
    // being the healthier state. max_alloc is the figure that decides whether a
    // document can be built; the page says so in a tooltip.
    //
    // Compute in fixed-point to avoid float in the hot path.
    out.heapFree = ESP.getFreeHeap();
#if defined(ARDUINO_ARCH_ESP32)
    out.heapMin      = ESP.getMinFreeHeap();
    out.hasHeapMin   = true;
    out.heapMaxAlloc = ESP.getMaxAllocHeap();
    out.chip         = ESP.getChipModel();
    // The model alone does not tell an ESP32-P4 v1.x from a v3.x, whose
    // images are not interchangeable, nor an ESP32 v1 from a v3.
    out.chipRev      = ESP.getChipRevision();
    out.hasChipRev   = true;
    out.cores        = ESP.getChipCores();
    out.temp         = temperatureRead();
    out.hasTemp      = true;
#elif defined(ARDUINO_ARCH_ESP8266)
    out.heapMaxAlloc = ESP.getMaxFreeBlockSize();
    out.chip         = "ESP8266";
    out.cores        = 1;
    // No minimum-heap tracking and no die-temperature sensor here; the flags
    // stay false, and the JSON leaves the two keys out rather than send zeros.
#endif
    out.heapFragPct = (out.heapFree > 0)
        ? (uint32_t)(100UL - (100ULL * out.heapMaxAlloc / out.heapFree)) : 0;
    out.cpuMhz    = ESP.getCpuFreqMHz();
    out.flashSize = ESP.getFlashChipSize();
}

bool AsyncConfigPortal::statusJson(char* buf, size_t len) const {
    // Interface-independent system info only — no network assumptions. The
    // figures come from systemStats(), which an application can call too.
    SystemStats s;
    systemStats(s);
    // The running image's MD5, to tell which build a device runs. The core
    // computes it once and keeps it. On ESP8266 it is over the image as it sits
    // in flash, whose flash-mode byte the updater or esptool may have changed,
    // so it can differ from the MD5 of the .bin file.
    const String md5 = ESP.getSketchMD5();

    int n = snprintf_P(buf, len,
        PSTR("{\"uptime_s\":%lu,\"heap_free\":%lu,"
#if defined(ARDUINO_ARCH_ESP32)
        "\"heap_min\":%lu,"
#endif
        "\"heap_max_alloc\":%lu,\"heap_frag_pct\":%lu,"
        "\"chip\":\"%s\","
#if defined(ARDUINO_ARCH_ESP32)
        "\"chip_rev\":%u,"
#endif
        "\"cores\":%u,\"cpu_mhz\":%lu,"
#if defined(ARDUINO_ARCH_ESP32)
        "\"temp\":%.0f,"
#endif
        "\"image_md5\":\"%s\",\"flash_size\":%lu,\"reset_reason\":\"%s\"}"),
        (unsigned long)s.uptimeS,
        (unsigned long)s.heapFree,
#if defined(ARDUINO_ARCH_ESP32)
        (unsigned long)s.heapMin,
#endif
        (unsigned long)s.heapMaxAlloc,
        (unsigned long)s.heapFragPct,
        s.chip,
#if defined(ARDUINO_ARCH_ESP32)
        (unsigned)s.chipRev,
#endif
        (unsigned)s.cores,
        (unsigned long)s.cpuMhz,
#if defined(ARDUINO_ARCH_ESP32)
        s.temp,
#endif
        md5.c_str(),
        (unsigned long)s.flashSize,
        s.resetReason);

    return (n > 0 && (size_t)n < len);
}
