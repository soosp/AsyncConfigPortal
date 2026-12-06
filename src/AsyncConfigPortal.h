#pragma once

#include <Arduino.h>
#include <atomic>
#include <functional>
#include <memory>
#include <stdarg.h>

#include <ESPAsyncWebServer.h>
#include <HttpDigestAuth.h>
#include "detail/hosted_config.h"   // CONFIG_PORTAL_HOSTED_OTA
#include "detail/load_config.h"     // CONFIG_PORTAL_MIN_FREE_BLOCK
#if CONFIG_PORTAL_HOSTED_OTA
#  include <mutex>
#  include <esp_timer.h>
#endif
#include "FirmwareMarker.h"   // FIRMWARE_VERSION, the cache validator
#include "detail/result_json.h" // the answer to a fetch() post
#if defined(ARDUINO_ARCH_ESP8266)
#  include <Ticker.h>          // one-shot restart timer (no FreeRTOS on ESP8266)
#  include <Schedule.h>        // hands the restart back to the cont context
#endif

// Buffer capacities. Convention: the macro (and the *_LEN constant) is the
// maximum *content* length excluding the null terminator; the matching *_SIZE
// constant is that plus one and is what buffer declarations use.

#ifndef CONFIG_PORTAL_JSON_ENDPOINT_LEN
// The largest consumer is NetConfigComponent's /netdata. With two interfaces,
// two DNS servers each, a long hostname and a 32-character SSID the document
// already reaches ~585 characters, so 512 was not enough for that combination
// (the provider returns false and the endpoint answers HTTP 500 rather than
// truncating, so the page simply fails to load). It is one static buffer,
// shared by these endpoints and by sendResult() (never in use by two at once:
// the handlers run in one task), so raising it costs static RAM, not heap or
// stack. sendResult() needs less than the default (resultJsonLen()); the
// buffer is never made smaller than that.
#  define CONFIG_PORTAL_JSON_ENDPOINT_LEN 768
#endif

#ifndef CONFIG_PORTAL_BACKUPDATA_LEN
// The /backupdata document: one object per section, each with a title, two
// paths and its extra restore fields. Sized for a handful of sections; raise it
// if a build registers many, or components with long field lists.
#  define CONFIG_PORTAL_BACKUPDATA_LEN 768
#endif

#ifndef CONFIG_PORTAL_SECTION_FIELDS_LEN
// Per-section extra-field list. One label/name/type triple runs about 75 bytes,
// and a component emits one pair per thing that needs a secret — NetConfig emits
// two fields per Wi-Fi profile, roughly 155 bytes. 160 was too tight for a
// second Wi-Fi profile and failed in the worst direction: the section rendered
// with no fields at all, leaving the user no box to type the password into while
// the device refused the restore for want of one.
#  define CONFIG_PORTAL_SECTION_FIELDS_LEN 320
#endif

#ifndef CONFIG_PORTAL_MAX_PAGES
#  define CONFIG_PORTAL_MAX_PAGES 16
#endif

#ifndef CONFIG_PORTAL_MAX_BACKUP_SECTIONS
#  define CONFIG_PORTAL_MAX_BACKUP_SECTIONS 4
#endif

#ifndef CONFIG_PORTAL_MAX_RESET_HANDLERS
#  define CONFIG_PORTAL_MAX_RESET_HANDLERS 4
#endif

#ifndef CONFIG_PORTAL_PROJECT_LEN
#  define CONFIG_PORTAL_PROJECT_LEN 340
#endif

#ifndef CONFIG_PORTAL_MENU_LEN
#  define CONFIG_PORTAL_MENU_LEN 512
#endif

#ifndef CONFIG_PORTAL_STATUS_LEN
#  define CONFIG_PORTAL_STATUS_LEN 512
#endif

#ifndef CONFIG_PORTAL_LOG_LEN
#  define CONFIG_PORTAL_LOG_LEN 160
#endif

// ESP8266: how many log lines from the system context may wait at once for the
// cont context (see setLogger()). Each costs a heap copy of the line until
// loop() comes round; beyond the limit a line goes to the sink at once.
#ifndef CONFIG_PORTAL_LOG_DEFER_MAX
#  define CONFIG_PORTAL_LOG_DEFER_MAX 4
#endif

// Delay (ms) before the deferred restart, so the HTTP response flushes first.
#ifndef CONFIG_PORTAL_RESTART_DELAY_MS
#  define CONFIG_PORTAL_RESTART_DELAY_MS 600
#endif

// Stack (bytes) of the ESP32 task that runs the deferred restart. It also runs
// the onBeforeRestart() callback, where an application typically writes NVS,
// which needs more than the bare restart did. Unused on ESP8266, which has no
// such task: there the callback runs on loop()'s own stack.
#ifndef CONFIG_PORTAL_RESTART_STACK
#  define CONFIG_PORTAL_RESTART_STACK 4096
#endif

/**
 * @brief Reusable base class for a modular web configuration interface.
 *
 * Provides the common scaffolding every project needs — HTTP digest auth,
 * a dynamic menu, system-info Status page, an Other page (OTA / restart /
 * factory reset / password change), and the shared REST helpers —
 * while letting a subclass add project-specific pages via registerRoutes().
 *
 * Design:
 *   - Universal parts live here (auth, system status, OTA). Interface- and
 *     project-specific parts (the Network page, GPS/NTP pages) are added by
 *     the subclass, because only it knows the network model and config store.
 *   - Content is added by *composition*: addPage() / addJsonEndpoint() /
 *     addPostHandler(). A subclass typically calls these from registerRoutes().
 *   - The menu is built dynamically from registered pages, ordered by an
 *     int8_t weight (see MENU_* constants), not by registration order — so the
 *     base can register "Other" early yet keep it last in the menu.
 *
 * What the base can serve without any network hardware:
 *   The default Status page shows only interface-independent system info
 *   (uptime, heap, chip, reset reason). A subclass overrides statusJson()
 *   (and optionally statusPageHtml()) to add IP/MAC from whatever interface
 *   it actually has (ETH, Wi-Fi, or both).
 *
 * Threading note:
 *   ESPAsyncWebServer runs in the AsyncTCP task. Pin that task to core 0 via
 *   build flags (e.g. -DCONFIG_ASYNC_TCP_RUNNING_CORE=0) so it never competes
 *   with the PPS discipline / NTP tasks on core 1.
 *
 * Platform: ESP32 family (Arduino-ESP32), ESPAsyncWebServer + HttpDigestAuth.
 */
class AsyncConfigPortal {
public:
    // -------------------------------------------------------------------------
    // Menu ordering weights (int8_t; -1 = hidden). Named for the common levels;
    // subclasses may also pass raw intermediate values (e.g. 75).
    // -------------------------------------------------------------------------

    // Ordering follows what a page costs to look at: the read-only views come
    // first, so anything a passer-by may check sits at the front of the menu,
    // and the pages that change the device — and ask for a login — are grouped
    // at the end. Status, Net status | project pages | Network, Backup, Other.
    static constexpr int8_t MENU_HIDDEN    =  -1;  ///< Not shown in the menu
    static constexpr int8_t MENU_STATUS    =   0;  ///< Status — first
    static constexpr int8_t MENU_NETSTATUS =  10;  ///< Net status — read-only too
    static constexpr int8_t MENU_NORMAL    =  50;  ///< Project pages — default
    static constexpr int8_t MENU_NET       = 100;  ///< Network — near the end
    static constexpr int8_t MENU_OTHER     = 110;  ///< Other — last

    /** @brief Maximum number of registrable pages (menu + hidden).
     *
     * Overridable with CONFIG_PORTAL_MAX_PAGES, as the backup-section and
     * reset-handler registries are. This is the one most likely to fill up —
     * every built-in page, every module and every project page takes a slot —
     * and addPage() returning false is how a page that could not register makes
     * itself known. */
    static constexpr uint8_t MAX_PAGES = CONFIG_PORTAL_MAX_PAGES;

    // -------------------------------------------------------------------------
    // Buffer budgets (named rather than scattered literals)
    //
    // *_LEN is the maximum content length excluding the null terminator (this is
    // the knob); *_SIZE is the buffer declaration size, always _LEN + 1.
    // -------------------------------------------------------------------------

    /** @brief Max /json endpoint body from an addJsonEndpoint provider. A JSON
     *  exceeding this makes the endpoint return HTTP 500 rather than truncate. */
    static constexpr size_t JSON_ENDPOINT_LEN  = CONFIG_PORTAL_JSON_ENDPOINT_LEN;
    static constexpr size_t JSON_ENDPOINT_SIZE = JSON_ENDPOINT_LEN + 1;

    /** @brief Max /project metadata document length. */
    static constexpr size_t PROJECT_LEN  = CONFIG_PORTAL_PROJECT_LEN;
    static constexpr size_t PROJECT_SIZE = PROJECT_LEN + 1;

    /** @brief Max /menu document length. */
    static constexpr size_t MENU_LEN  = CONFIG_PORTAL_MENU_LEN;
    static constexpr size_t MENU_SIZE = MENU_LEN + 1;

    /** @brief Max /status document length. */
    static constexpr size_t STATUS_LEN  = CONFIG_PORTAL_STATUS_LEN;
    static constexpr size_t STATUS_SIZE = STATUS_LEN + 1;

    /** @brief Max formatted log line length. */
    static constexpr size_t LOG_LEN  = CONFIG_PORTAL_LOG_LEN;
    static constexpr size_t LOG_SIZE = LOG_LEN + 1;

    // -------------------------------------------------------------------------
    // Auth level for a route
    // -------------------------------------------------------------------------

    enum class AuthLevel : uint8_t {
        None = 0,   ///< Public — no authentication
        Required,   ///< Requires valid digest credentials
    };

    // -------------------------------------------------------------------------
    // Callback types
    // -------------------------------------------------------------------------

    /** @brief Fills @p buf with a JSON body; returns true on success. */
    using JsonProvider = std::function<bool(char* buf, size_t len)>;

    /**
     * @brief Emits a section's extra restore fields as a JSON array.
     *
     * Field descriptors, not markup: the page builds the inputs itself, so a
     * component cannot inject arbitrary HTML into a built-in page, and nothing
     * has to be HTML-escaped through JSON. Each element is
     *
     *     {"name":"...","label":"...","type":"checkbox"|"password"[,"checked":0|1]}
     *
     * The two types are not a placeholder set. Extra fields exist for exactly
     * one reason — a secret cannot travel in a backup document, because putting
     * it there would undo the write-only property that keeps it out of every
     * other response. Anything that is not a secret belongs in the document, so
     * before adding a type, ask why the value is not simply backed up.
     *
     * @return false on failure; the section then renders without extra fields.
     */
    using FieldProvider = std::function<bool(char* buf, size_t len)>;

    /**
     * @brief Erases one component's persisted state for a factory reset.
     *
     * @return false if anything could not be erased. The reset does not stop:
     *         every handler runs and the device restarts regardless. A device
     *         left half-erased but still running, with no clear signal, is
     *         worse than one that reboots into a known-mostly-default state
     *         and can simply be reset again.
     */
    using ResetFn = std::function<bool()>;

    /**
     * @brief JSON source that returns a pointer to storage it owns itself.
     *
     * The alternative to JsonProvider, for components whose document is large or
     * whose size depends on their own configuration. Such a component sizes and
     * owns its buffer in its own header, which keeps the size and any size check
     * in one translation unit — a macro that only reaches some translation units
     * (the Arduino IDE compiles library sources separately from the sketch) can
     * then no longer make the two disagree.
     *
     * Return nullptr to report failure; the endpoint answers HTTP 500. The
     * returned text is copied into the response before the handler returns.
     */
    using JsonSource = std::function<const char*()>;

    /**
     * @brief Releases a JsonSource's buffer once its streamed response has been
     *        fully sent (or the client disconnected). See the streaming
     *        addJsonEndpoint() overload.
     */
    using JsonRelease = std::function<void()>;

    /** @brief Handles a POST request (subclass writes its own config store). */
    using PostHandler = std::function<void(AsyncWebServerRequest* req)>;

    /**
     * @brief Called for each chunk of an uploaded file.
     *
     * Mirrors ESPAsyncWebServer's upload callback minus the filename, which no
     * caller in this library has needed: @p index is this chunk's offset in the
     * file, @p final marks the last one. Fires several times per request, before
     * the completion handler runs.
     */
    using UploadHandler = std::function<void(AsyncWebServerRequest* req,
                                             size_t index, uint8_t* data,
                                             size_t len, bool final)>;

    /**
     * @brief Severity level carried by the log hook.
     *
     * Lets the application map diagnostics to the ESP log severities
     * (ESP_LOGE/W/I/D) so an industrial deployment can filter by level,
     * instead of everything landing at a single severity.
     */
    enum class LogLevel : uint8_t {
        Error = 0,  ///< Operation failed / subsystem fault (e.g. OTA write error)
        Warn,       ///< Attempt blocked or state change worth noticing (e.g. OTA rejected)
        Info,       ///< Normal milestone (e.g. OTA success)
        Debug,      ///< Verbose diagnostic
    };

    /** @brief Optional log sink. If unset, the server is silent — it never
     *  assumes a configured Serial. Set via setLogger() to route diagnostics
     *  to Serial, SafeSerial, or anywhere.
     *
     *  @param level maps to the ESP log severities (ESP_LOGE/W/I/D).
     *  @param tag   names the subsystem that emitted the line ("ota", ...).
     *               Pass it straight to ESP_LOGx as the tag — ESP_LOGx accepts a
     *               runtime tag — so the log is filterable per subsystem via
     *               esp_log_level_set() instead of collapsing into one label for
     *               the whole server. Always a string literal, never null. */
    using LogFn = std::function<void(LogLevel level, const char* tag, const char* msg)>;

    /**
     * @brief Why the portal is about to restart the device.
     *
     * Only the restarts the portal itself performs. A save on the Network, MQTT
     * or Backup page that needs a restart is the application's (onSaved), so it
     * knows already and has no value here.
     */
    enum class RestartReason : uint8_t {
        Firmware,     ///< a firmware upload succeeded; the new image boots, unconfirmed
        Revert,       ///< "Boot previous": the older firmware in the other slot boots
        Request,      ///< the Restart button; the same firmware boots again
        FactoryReset, ///< after the reset handlers ran: what they erased must not be saved again
        Coprocessor,  ///< the ESP-Hosted co-processor was updated; ESP-Hosted resets the host
                      ///< within ~100 ms of activating it, so this runs just before that
    };

    /**
     * @brief Called once, just before a restart the portal performs.
     *
     * For what must not be lost and is not saved already: a running total, a
     * counter. Not for anything slow: the restart waits for it.
     *
     * The reason matters. On FactoryReset the reset handlers have already
     * erased their namespaces, and saving would write back what was just
     * erased. On Revert the firmware that boots next is older and may not read
     * a record in a newer format.
     *
     * Where it runs: on ESP32 in the portal's short-lived restart task, after
     * the response has gone out — concurrently with loop(), so only what is
     * safe from another task belongs here (an NVS write through Preferences is;
     * an MQTT publish through a client loop() also uses is not). On ESP8266 in
     * the cont context between two loop() passes, like the restart itself.
     */
    using RestartFn = std::function<void(RestartReason reason)>;

    // -------------------------------------------------------------------------
    // Constructor / Destructor
    // -------------------------------------------------------------------------

    /**
     * @brief Constructs the server on the given port (default 80).
     * @param port TCP port for the HTTP server.
     */
    explicit AsyncConfigPortal(uint16_t port = 80);

    virtual ~AsyncConfigPortal() = default;

    AsyncConfigPortal(const AsyncConfigPortal&)            = delete;
    AsyncConfigPortal& operator=(const AsyncConfigPortal&) = delete;

    // -------------------------------------------------------------------------
    // Lifecycle
    // -------------------------------------------------------------------------

    /**
     * @brief Wires up the common routes, calls registerRoutes(), and starts.
     *
     * Registers the system endpoints (/css, /favicon.ico, /menu, /project,
     * /chkauth, /logout), the default Status and Other pages, then invokes
     * registerRoutes() so the subclass can add its own pages, and finally
     * begins the underlying AsyncWebServer.
     *
     * @param auth Digest-auth credentials store. Must outlive this server.
     */
    void begin(HttpDigestAuth& auth);

    // -------------------------------------------------------------------------
    // Content registration (composition API)
    // -------------------------------------------------------------------------

    /**
     * @brief Registers an HTML page and (if visible) a menu entry.
     *
     * @param path  URL path, e.g. "/gps".
     * @param label Menu label, e.g. "GPS". Ignored if @p order is MENU_HIDDEN.
     * @param html  PROGMEM HTML body served at @p path (JS fills it via REST).
     * @param auth  Whether the page requires authentication.
     * @param order Menu weight; MENU_HIDDEN to omit from the menu.
     * @return false if the page registry is full (MAX_PAGES reached).
     */
    bool addPage(const char* path, const char* label, const char* html,
                 AuthLevel auth = AuthLevel::None, int8_t order = MENU_NORMAL);

    /**
     * @brief Registers a GET endpoint that returns a JSON body.
     *
     * Not a menu entry. Used for the data the pages fetch (e.g. "/gpsdata").
     *
     * @param path      URL path.
     * @param provider  Fills the JSON body (buffer is JSON_ENDPOINT_SIZE bytes).
     * @param auth      Whether the endpoint requires authentication.
     * @return true (reserved for future failure signalling; always registers).
     */
    bool addJsonEndpoint(const char* path, JsonProvider provider,
                         AuthLevel auth = AuthLevel::None);

    /**
     * @brief Registers a JSON endpoint served from the caller's own storage.
     * @see JsonSource for when to prefer this over the JsonProvider form.
     */
    bool addJsonEndpoint(const char* path, JsonSource source,
                         AuthLevel auth = AuthLevel::None);

    /**
     * @brief Streaming JsonSource endpoint, for bodies too large to copy into a
     *        String on a fragmented heap (the ESP8266 failure mode).
     *
     * The body is streamed straight from the source's buffer — no String copy.
     * The buffer must therefore stay valid until the send completes, so the
     * source keeps it claimed and returns it *without* releasing; @p release is
     * then called exactly once, when the response has been fully sent or the
     * client disconnects, for the source to unlock/free it. A nullptr from the
     * source yields HTTP 500 and @p release is not called (the source handles
     * its own failure path).
     */
    bool addJsonEndpoint(const char* path, JsonSource source,
                         JsonRelease release, AuthLevel auth = AuthLevel::None);

    /**
     * @brief Registers a POST handler (e.g. the subclass's "/net" save).
     *
     * @param path     URL path.
     * @param handler  Handles the request (parse args, write config store).
     * @param auth     Whether the endpoint requires authentication.
     * @return true (reserved for future failure signalling; always registers).
     */
    bool addPostHandler(const char* path, PostHandler handler,
                        AuthLevel auth = AuthLevel::Required);

    /**
     * @brief Replaces the stylesheet served on /css.
     *
     * @param css A PROGMEM stylesheet, or nullptr to restore the built-in one.
     *
     * Runtime rather than compile-time on purpose: the handler that serves /css
     * lives in the library's own translation unit, so a `#define` in a sketch
     * never reaches it, and a macro passed through build flags would name a
     * symbol that unit cannot see. A pointer set from setup() has neither
     * problem. Taking this route means the built-in sheet stays in flash; see
     * docs/CSS.md if that matters.
     */
    void setCss(const char* css) { _css = css; }

    /**
     * @brief Appends an application stylesheet after the one served on /css.
     *
     * Later rules win by cascade order, so a supplement only states what differs
     * — usually a handful of colour variables. Every page loads the same /css,
     * the built-in ones included, so this restyles the whole portal.
     *
     * @param css A PROGMEM stylesheet, or nullptr for none.
     */
    void setCssExtra(const char* css) { _cssExtra = css; }

    /**
     * @brief How a state-changing request (POST, and any method other than
     *        GET, HEAD and OPTIONS) is checked for where it came from.
     *
     * Cross-site request forgery: a page on another site can make the
     * browser post to the device, and the browser adds the stored digest
     * credentials by itself. It cannot forge the Origin or Referer header,
     * so a request whose Origin (or, without one, Referer) does not name the
     * Host it was sent to is refused with 403.
     */
    enum class OriginCheck : uint8_t {
        /// Origin or Referer must name this host; a request with neither is
        /// refused. Every current browser sends Origin with a POST; a script
        /// adds it (curl -H "Origin: http://<device>"). The default.
        Strict = 0,
        /// As Strict, but a request with neither header is let through (old
        /// clients, scripts that cannot set a header).
        Lenient,
        /// No check. For debugging only: every authenticated browser session
        /// can then be used by any site the same browser visits.
        Off
    };

    /**
     * @brief Confirmation of an updated firmware, for the bootloader's
     *        rollback (ESP32; the ESP8266 has none).
     *
     * With `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE` the bootloader starts a
     * newly written image once, unconfirmed; if the device resets before
     * the image confirms itself — a crash in setup(), a watchdog — the
     * next boot goes back to the firmware in the other slot. The Arduino
     * core would confirm every image before setup() runs, which defeats
     * this; the portal defers that (`verifyRollbackLater()`), and confirms
     * instead some seconds after boot (setFirmwareConfirmDelay(); 60 by
     * default, 0 confirms in begin()) — the device has run that long
     * without a reset. Who confirms is setFirmwareConfirmBy(): the portal,
     * from a timer (the default); or the application, which then calls
     * confirmFirmwareWhenDue() from loop(), so that the main loop running
     * is part of what is confirmed. An application that takes this on must
     * make that call: an image never confirmed is rolled back at the next
     * reset, however long it ran.
     *
     * A reset in the first seconds after an update is therefore a rollback,
     * unless something deliberate came first: an authenticated request that
     * changes state (a save, a restore, Restart, Factory reset; not Boot
     * previous) confirms the image before its handler runs. The firmware has
     * started and is serving its user, which is what the delay waits for;
     * and a save may write a record the previous firmware cannot read. An
     * application confirms likewise, with confirmFirmware(), before a
     * restart of its own (a command, a button). Until the image is
     * confirmed, firmwarePending() is true.
     */
    enum class FirmwareConfirm : uint8_t {
        Timer = 0,     ///< the portal, from a timer, the delay after boot
        Application    ///< the application, with confirmFirmwareWhenDue()
    };
    void setFirmwareConfirmBy(FirmwareConfirm by) { _fwConfirmBy = by; }
    void setFirmwareConfirmDelay(uint32_t seconds) { _fwConfirmDelayS = seconds; }
    uint32_t firmwareConfirmDelay() const { return _fwConfirmDelayS; }

    /**
     * @brief For FirmwareConfirm::Application, from loop(): confirms the
     *        firmware once the uptime has reached the delay. Does the work
     *        once; the calls after that cost a comparison. true on the call
     *        that confirmed.
     */
    bool confirmFirmwareWhenDue();

    /** @brief Whether the running firmware is still an unconfirmed update. */
    static bool firmwarePending();

    /**
     * @brief Confirms the running firmware: the bootloader keeps it from
     *        now on. Idempotent. true if the image is confirmed (now or
     *        before); false if the state could not be written.
     */
    static bool confirmFirmware();

    /**
     * @brief Whether the other slot holds an image the bootloader rolled
     *        back from — the last update failed to confirm — until the next
     *        update overwrites that slot.
     */
    static bool firmwareRolledBack();

    /**
     * @brief Whether this is the first boot after a rollback: true from
     *        begin() on, in this boot only, once per rolled-back image (its
     *        ELF SHA-256 is noted in NVS, namespace "acp"). For the
     *        application to tell someone — the portal only logs it. An
     *        image rolled back again after a new update counts anew.
     */
    bool firmwareJustRolledBack() const { return _fwJustRolledBack; }

    /**
     * @brief Sets the cross-site request check. Strict by default.
     *
     * Covers every route, the built-in ones, the components' and the
     * application's: a server-wide middleware checks the request before its
     * handler runs. Upload handlers registered with addUploadHandler() and the
     * firmware update also check each chunk, because the server hands upload
     * data to the handler before the middleware runs; an upload route set up
     * directly on server() does not get that per-chunk check.
     */
    void setOriginCheck(OriginCheck check) { _originCheck = check; }
    OriginCheck originCheck() const { return _originCheck; }

    /**
     * @brief Supplies the icon served at /favicon.ico.
     *
     * The route exists either way; with no icon set it answers 204, which stops
     * the browser retrying and is all a portal strictly needs. This fills it in.
     *
     * A route rather than a data URI in each page's head. The head is per page,
     * so a data URI is repeated in every one of them — and still leaves the
     * library's own pages without an icon, since a project cannot reach into
     * them. One endpoint covers every page, stores the bytes once, and carries
     * the same ETag as the other static assets, so a browser fetches it once per
     * firmware version.
     *
     * @param body PROGMEM. Must outlive the server.
     * @param len  Length in bytes.
     * @param type Content type. This is what decides how the browser reads the
     *             body — not the ".ico" in the path — so an SVG served here
     *             works everywhere that matters.
     *
     * SVG is usually the better choice on a device: a trefoil is a few hundred
     * bytes of path data against several kilobytes for the equivalent PNG, and
     * it scales to whatever size the browser asks for.
     */
    void setFavicon(const uint8_t* body, size_t len, const char* type) {
        _favicon = body; _faviconLen = len; _faviconType = type;
    }

    /// Convenience for the usual case: a NUL-terminated PROGMEM SVG.
    void setFavicon(const char* svg, const char* type = "image/svg+xml") {
        setFavicon((const uint8_t*)svg, strlen_P(svg), type);
    }

    /**
     * @brief Serve a PROGMEM body safely on both platforms.
     *
     * On ESP8266 a plain send() would byte-read flash and fault (LoadStoreError),
     * so the body is streamed with FPSTR, which reads PROGMEM correctly; ESP32
     * flash is memory-mapped, so a plain send() is fine. Part of the composition
     * API: components (e.g. NetConfigComponent) that serve their own PROGMEM
     * pages from a handler should use this instead of req->send().
     */
    static void sendProgmem(AsyncWebServerRequest* req, int code,
                            const char* type, const char* body,
                            const char* extra) {
        // Two PROGMEM segments sent as one body. Used for the stylesheet, where
        // an application supplement follows the built-in sheet, so that later
        // rules win by cascade order without the application having to restate
        // the whole sheet.
        const size_t n1 = strlen_P(body);
        const size_t n2 = extra ? strlen_P(extra) : 0;
        const size_t total = n1 + n2;
        AsyncWebServerResponse* r = req->beginChunkedResponse(type,
            [body, extra, n1, total](uint8_t* dst, size_t maxLen, size_t index) -> size_t {
                const size_t rem = total - index;
                size_t n = rem < maxLen ? rem : maxLen;
                if (!n) return 0;
                if (index < n1) {                       // still in the first segment
                    if (index + n > n1) n = n1 - index;
                    memcpy_P(dst, body + index, n);
                } else {
                    memcpy_P(dst, extra + (index - n1), n);
                }
                return n;
            });
        r->setCode(code);
        req->send(r);
    }

    /**
     * @brief Answers a static asset from cache when the browser already has it.
     *
     * Call before sending; if it returns true the reply is already made.
     *
     * @section why Why this matters more than it looks
     * A page is not one request. The browser fetches the HTML, the stylesheet,
     * one or two scripts, the menu, the project block and whatever data the page
     * polls — six or seven at once, each with its own request object, response
     * object and chunk buffer. On an ESP8266 that peak was measured at about
     * 12 kB for a plain status page, which is most of what is left once Wi-Fi,
     * the async server and an MQTT session have taken theirs. It is why a page
     * loads at boot and stops loading later.
     *
     * The assets that make up most of those requests — the stylesheet and the
     * scripts — are identical for the lifetime of a firmware image. Letting the
     * browser keep them turns seven requests into three or four, and the peak
     * falls with it.
     *
     * @section version The tag is the firmware version, or a build stamp
     * Content hashing would be exact and needs the content in RAM to hash.
     * FIRMWARE_VERSION is already known, costs nothing, and has the right
     * semantics for a released device: assets change when the firmware changes
     * and at no other time. It also fixes the trap where an OTA update leaves
     * the browser showing the previous version's page with no way to tell.
     *
     * During development the version does not move between builds, and a page
     * added to the menu is then invisible to a browser that holds the old one
     * — a hard reload does not help, because the menu is fetched by script,
     * outside the reload's no-cache scope. setCacheTag() lets the application
     * supply a value that changes with every build instead:
     * @code
     * web.setCacheTag(AsyncConfigPortal::cacheTagOf(__DATE__ " " __TIME__));
     * @endcode
     * The stamp comes from the application's own translation unit, which is
     * recompiled whenever a page or a component header it includes changes —
     * a build flag would change every build and force a full rebuild each time.
     *
     * `no-cache` rather than a max-age: the browser must ask, but the answer is
     * a 20-byte 304 rather than a 4 kB body. A max-age would be faster still and
     * would keep serving a stale asset after an update for as long as it lasted.
     */
    /**
     * @brief Replaces FIRMWARE_VERSION as the ETag with a value of the
     *        application's choosing — typically a build stamp, see above.
     *        Call before begin(). Static, like the validator it feeds: one
     *        tag per firmware, however many portals it runs.
     */
    static void setCacheTag(uint32_t tag) { _cacheTag() = tag; }

    /** @brief The tag in effect: FIRMWARE_VERSION unless setCacheTag() ran. */
    static uint32_t cacheTag() { return _cacheTag(); }

    /**
     * @brief FNV-1a hash of a string, for turning a build stamp into a tag.
     *        constexpr, so `cacheTagOf(__DATE__ " " __TIME__)` is a constant.
     */
    static constexpr uint32_t cacheTagOf(const char* s, uint32_t h = 2166136261u) {
        return *s ? cacheTagOf(s + 1, (h ^ static_cast<uint8_t>(*s)) * 16777619u) : h;
    }

    static bool cacheHit(AsyncWebServerRequest* req) {
        // A hard reload sends "Cache-Control: no-cache" — and, from Firefox,
        // "Pragma: no-cache" as well. That is the client saying it does not want
        // a validated copy, and RFC 9111 makes the request directive binding on
        // the origin server, not only on caches in between. Answering 304 anyway
        // is why Ctrl+Shift+R appeared to do nothing after a page changed.
        //
        // An ordinary reload sends neither, so it still gets its 304 and the
        // saving that comes with it. The two cases stay distinguishable, which
        // is the whole point of honouring the header.
        const AsyncWebHeader* cc = req->getHeader("Cache-Control");
        if (cc && cc->value().indexOf("no-cache") >= 0) return false;
        const AsyncWebHeader* pr = req->getHeader("Pragma");
        if (pr && pr->value().indexOf("no-cache") >= 0) return false;

        char tag[16];
        snprintf(tag, sizeof(tag), "\"%lu\"", (unsigned long)cacheTag());

        const AsyncWebHeader* h = req->getHeader("If-None-Match");
        if (h && h->value() == tag) {
            AsyncWebServerResponse* r = req->beginResponse(304);
            r->addHeader("ETag", tag);
            r->addHeader("Cache-Control", "no-cache");
            req->send(r);
            return true;
        }
        return false;
    }

    /// Storage for the tag. A function-local static keeps this header-only
    /// and gives one instance per firmware, which is what an ETag is.
    static uint32_t& _cacheTag() { static uint32_t t = FIRMWARE_VERSION; return t; }

    /// Adds the validator headers to a response about to be sent.
    static void addCacheHeaders(AsyncWebServerResponse* r) {
        char tag[16];
        snprintf(tag, sizeof(tag), "\"%lu\"", (unsigned long)cacheTag());
        r->addHeader("ETag", tag);
        r->addHeader("Cache-Control", "no-cache");
    }

    /**
     * @brief Sends a PROGMEM body of a known length.
     *
     * The overload below derives the length with strlen_P(), which is right for
     * a page and wrong for anything binary: a PNG or an ICO ends at its first
     * zero byte. Pass the length when the body is not text.
     */
    static void sendProgmem(AsyncWebServerRequest* req, int code,
                            const char* type, const uint8_t* body, size_t len) {
#if defined(ARDUINO_ARCH_ESP8266)
        // Stream straight out of flash. A plain send() would byte-read PROGMEM
        // and fault; buffering the page into a response stream would copy the
        // whole thing into RAM, and several assets loading at once exhaust the
        // heap. Chunked + memcpy_P costs only the TCP chunk.
        AsyncWebServerResponse* r = req->beginChunkedResponse(type,
            [body, len](uint8_t* dst, size_t maxLen, size_t index) -> size_t {
                const size_t rem = len - index;
                const size_t n = rem < maxLen ? rem : maxLen;
                if (n) memcpy_P(dst, body + index, n);
                return n;
            });
        r->setCode(code);
        if (code == 200) addCacheHeaders(r);
        req->send(r);
#else
        AsyncWebServerResponse* r = req->beginResponse(code, type, body, len);
        if (code == 200) addCacheHeaders(r);
        req->send(r);
#endif
    }

    static void sendProgmem(AsyncWebServerRequest* req, int code,
                            const char* type, const char* body) {
        sendProgmem(req, code, type, (const uint8_t*)body, strlen_P(body));
    }

    /**
     * @brief Sends a short PROGMEM body — an error line, not a page.
     *
     * sendProgmem() above streams a chunked response, which is what a page
     * needs and more machinery than a one-line message deserves. This is the
     * short form.
     *
     * No platform split is needed, which is worth stating because the obvious
     * spelling does need one. send_P() forwards to beginResponse_P() on
     * ESP8266, and that overload carries a deprecation attribute with no
     * platform guard, so the correct ESP8266 call warns from inside the
     * library's own header.
     *
     * The pointer-and-length overload of beginResponse() avoids it entirely: it
     * builds an AsyncProgmemResponse, which fills its buffer with memcpy_P and
     * so reads flash correctly on ESP8266 and ordinary memory on ESP32. The
     * char* overload is not a substitute — without a template callback it
     * builds an AsyncBasicResponse instead, which byte-reads the pointer and
     * faults on a flash address.
     *
     * @param body PROGMEM string, i.e. a PSTR() literal. A RAM string sent
     *             through here would be read as a flash address on ESP8266.
     */
    static void sendProgmemLine(AsyncWebServerRequest* req, int code,
                                const char* type, PGM_P body) {
        req->send(req->beginResponse(code, type,
                                     (const uint8_t*)body, strlen_P(body)));
    }

    // -------------------------------------------------------------------------
    // Answers to forms posted with fetch() (pfSubmit() in /common.js)
    // -------------------------------------------------------------------------

    /// Longest result code ("ok", "bad_port", "storage_error", ...).
    static constexpr size_t RESULT_CODE_LEN = 31;
    /// Longest message the library's own components send. An application
    /// with longer ones passes its own buffer (see sendResult()).
    static constexpr size_t RESULT_MESSAGE_LEN = 160;
    /// Longest URL in an answer: "http://" + an IPv4 address and a port + "/".
    static constexpr size_t RESULT_URL_LEN = 40;

    /**
     * @brief The longest answer with a message of @p messageLen bytes: the
     *        frame, a code of RESULT_CODE_LEN, the message escaped (counted
     *        twice) and a URL. Size a caller buffer as resultJsonLen(n) + 1.
     */
    static constexpr size_t resultJsonLen(size_t messageLen) {
        return sizeof(acp_detail::RESULT_JSON_FRAME) - 1 + RESULT_CODE_LEN + 2 * messageLen
               + RESULT_URL_LEN;
    }

    /**
     * @brief Answers a form posted with fetch():
     *        `{"result":"ok"}`, or `{"result":"bad_port","index":1,
     *        "message":"...","restart":true}` with the parts that apply.
     *
     * The page (pfSubmit()) ties @p result to a field where it knows the
     * code, shows @p message otherwise, and with @p restart covers the page
     * until the device is back. The status code is the request's outcome as
     * with a plain form: 200 saved, 400 refused, 409/503 busy, 413 too large,
     * 500 applied but not stored.
     *
     * Built in the buffer the JSON endpoints share, then copied by the
     * server into its response, so no stack buffer and no new static RAM. A
     * message longer than RESULT_MESSAGE_LEN may be cut (at a character, with
     * "…"); the code never is.
     *
     * @param result  Machine name, at most RESULT_CODE_LEN bytes.
     * @param index   The item the answer refers to; -1 for none.
     * @param message Text for the user (RAM); null for none.
     * @param restart The device restarts to apply what was saved.
     * @param url     Where to try the device after the restart if it does not
     *                come back at this address (a new static address, as
     *                "http://192.168.1.50/"); null for none. The page shows
     *                it as a link; it does not go there by itself.
     */
    static void sendResult(AsyncWebServerRequest* req, int code, const char* result,
                           int16_t index = -1, const char* message = nullptr,
                           bool restart = false, const char* url = nullptr);

    /// sendResult() with the message in flash: a PSTR() literal.
    static void sendResult_P(AsyncWebServerRequest* req, int code, const char* result,
                             int16_t index, PGM_P message, bool restart = false);

    /**
     * @brief sendResult() built in the caller's buffer, for messages longer
     *        than RESULT_MESSAGE_LEN (a list that grows with the device's
     *        size, for instance). Size @p buf as resultJsonLen(longest) + 1
     *        from the application's own bounds; it is free again on return.
     */
    static void sendResult(AsyncWebServerRequest* req, int code, const char* result,
                           int16_t index, const char* message, bool restart,
                           char* buf, size_t size);

    /**
     * @brief Build a chunked response that streams a RAM buffer without copying
     *        it into a String (which fails for multi-KB bodies on a fragmented
     *        ESP8266 heap).
     *
     * The buffer must stay valid until sending finishes; @p release runs exactly
     * once when it does — on the final chunk or on client disconnect — for the
     * caller to unlock/free it. Returns the response so the caller can add
     * headers before req->send().
     */
    static AsyncWebServerResponse* beginStreamed(AsyncWebServerRequest* req,
                                                 const char* body, const char* type,
                                                 JsonRelease release) {
        const size_t total = body ? strlen(body) : 0;
        auto done = std::make_shared<bool>(false);
        auto fire = [done, release]() { if (release && !*done) { *done = true; release(); } };
        AsyncWebServerResponse* r = req->beginChunkedResponse(type,
            [body, total, fire](uint8_t* dst, size_t maxLen, size_t index) -> size_t {
                const size_t rem = total - index;
                const size_t n = rem < maxLen ? rem : maxLen;
                if (n) memcpy(dst, body + index, n);
                if (index + n >= total) fire();     // last data chunk (or the 0 terminator)
                return n;
            });
        req->onDisconnect([fire]() { fire(); });     // covers an early disconnect
        return r;
    }

    /**
     * @brief Registers a section on the built-in Backup page.
     *
     * The page and its menu entry come into existence with the first section:
     * a device whose whole configuration is two checkboxes should not carry a
     * Backup menu item it has no use for.
     *
     * Both paths are taken in one call deliberately. A component offering a
     * download but no upload — or the reverse — is a trap for the user, and
     * separate registration calls would make that state reachable.
     *
     * @param title        Section heading, e.g. "Network".
     * @param backupPath   POST route that returns the component's document as a
     *                     download.
     * @param restorePath  POST route that accepts it back as a file upload.
     * @param extraFields  Optional extra inputs for the restore form.
     * @param order        Weight within the page (same convention as menus).
     * @return false if the section registry is full.
     */
    bool addBackupSection(const char* title,
                          const char* backupPath,
                          const char* restorePath,
                          FieldProvider extraFields = nullptr,
                          int8_t order = MENU_NORMAL);

    /**
     * @brief Registers state to be erased by a factory reset.
     *
     * With no handler registered the reset still runs: it clears the stored
     * credentials and restarts. That is the base's own state — everything else
     * belongs to a component, and a component that does not register keeps its
     * data through a factory reset.
     *
     * @param what Short name for the log, e.g. "network". Not shown in the UI:
     *             a factory reset is all-or-nothing by definition, so there is
     *             nothing for the user to choose between — but when one part
     *             fails, the log has to be able to name it.
     * @param fn   Performs the erase.
     * @return false if the registry is full.
     */
    bool addResetHandler(const char* what, ResetFn fn);

    /**
     * @brief Registers a POST route that accepts an uploaded file.
     *
     * The difference from addPostHandler() is that the body is delivered in
     * pieces: @p onChunk runs repeatedly while the file arrives, @p onComplete
     * once afterwards. A handler that needs the whole document must accumulate
     * it itself — this library does not buffer it, because the right buffer size
     * and lifetime are the component's business, not the server's.
     *
     * Two things are easy to get wrong here, so they are done for the caller:
     *
     *   - Auth is checked on the chunk callback as well as on completion.
     *     Checking only the completion handler would let an unauthenticated
     *     client push a whole file through the chunk handler first and be
     *     refused afterwards, which is a free write into someone's buffer.
     *
     *   - Nothing is sent from the chunk callback. Refusing an upload by
     *     answering early or closing the connection leaves the browser with a
     *     broken transfer instead of an error page, because the client keeps
     *     sending regardless. The convention, which the OTA route already
     *     follows, is to swallow the remaining chunks without acting on them
     *     and deliver the verdict from @p onComplete.
     *
     * @param path       URL path.
     * @param onComplete Runs after the last chunk; sends the response.
     * @param onChunk    Runs per chunk; may be null to ignore the body.
     * @param auth       Whether the route requires authentication.
     * @return true (reserved for future failure signalling; always registers).
     */
    bool addUploadHandler(const char* path, PostHandler onComplete,
                          UploadHandler onChunk,
                          AuthLevel auth = AuthLevel::Required);

    /**
     * @brief Sets an optional log sink for diagnostics (OTA, restart, etc.).
     *
     * If never called, the server is silent — it does not assume a configured
     * Serial. Route to Serial, SafeSerial, or elsewhere as the app prefers.
     *
     * Where the sink runs. On ESP32, in the task that logged: loop(), the
     * AsyncTCP task for anything a request does (an OTA among it). On ESP8266
     * the request handlers run in the system context, on a small stack and
     * between loop() passes, where a sink should not touch the network — a
     * syslog sender, say. A line logged there is therefore handed to the cont
     * context with schedule_function() and reaches the sink after the current
     * loop() pass, in order, a few milliseconds late: an OTA's lines, its
     * success line included, which is queued ahead of the restart. At most
     * CONFIG_PORTAL_LOG_DEFER_MAX wait at once, each a heap copy of the line;
     * past that, or if the copy cannot be made, a line goes to the sink at once
     * as before. The tag must therefore be a string literal or otherwise
     * outlive the call, as every tag in the library is.
     */
    void setLogger(LogFn fn) { _log = std::move(fn); }

    /**
     * @brief Registers a callback run just before every restart the portal
     *        performs (RestartFn). Optional: without one the restarts are
     *        unchanged. Set it before begin().
     */
    void onBeforeRestart(RestartFn fn) { _onBeforeRestart = std::move(fn); }

    /**
     * @brief Writes a formatted line to the configured log sink.
     *
     * Public so that components attached by composition can report. They are
     * not subclasses and have no other channel: an HTTP status reaches the
     * browser, not the person reading the serial console.
     *
     * Does nothing when no sink is installed, so a caller never has to check.
     * Note that setLogger() must therefore run before anything that logs —
     * attach() included.
     *
     * The library's own diagnostics go through here too. A private variant
     * existed briefly to keep the internal path off the public contract; it was
     * dropped because the varargs form cannot delegate to another varargs
     * function, so the split bought a duplicated shim and nothing else. Add a
     * private _vlogf() only if the two paths ever genuinely need to differ.
     *
     * @param level Severity.
     * @param tag   Subsystem, e.g. "net". Kept filterable by the sink.
     * @param fmt   printf-style format; the line is truncated at LOG_LEN.
     */
    void logf(LogLevel level, const char* tag, const char* fmt, ...) const
        __attribute__((format(printf, 4, 5)));

    /** @brief va_list form of logf(), for callers forwarding their own varargs. */
    void vlogf(LogLevel level, const char* tag, const char* fmt,
               va_list ap) const;

    // -------------------------------------------------------------------------
    // Project metadata (shown on every page footer / title)
    // -------------------------------------------------------------------------

    /**
     * @brief The interface-independent system figures the Status page shows.
     *
     * Read the way the page reads them, so that an application's own logging
     * — a periodic health line, a boot report — gives the same numbers as the
     * page, from the same calls, instead of a second computation that can
     * drift from it. Fields a platform cannot provide are flagged rather than
     * zeroed: a reading that does not exist is not a reading of zero.
     */
    struct SystemStats {
        uint32_t    uptimeS      = 0;  ///< Seconds since boot
        const char* resetReason  = "unknown";  ///< poweron, software, panic,
                                       ///< watchdog, brownout, deepsleep, unknown
        uint32_t    heapFree     = 0;  ///< Free heap, bytes
        uint32_t    heapMin      = 0;  ///< Lowest free heap since boot (if hasHeapMin)
        uint32_t    heapMaxAlloc = 0;  ///< Largest allocatable block, bytes
        uint32_t    heapFragPct  = 0;  ///< 100 × (1 − maxAlloc / free); compare at like load
        const char* chip         = ""; ///< Chip model
        uint16_t    chipRev      = 0;  ///< Chip revision, major × 100 + minor:
                                       ///< 302 = v3.2 (if hasChipRev)
        unsigned    cores        = 1;
        uint32_t    cpuMhz       = 0;
        float       temp         = 0;  ///< Die temperature, °C (if hasTemp)
        uint32_t    flashSize    = 0;  ///< Bytes
        bool        hasHeapMin   = false;  ///< ESP32: yes; ESP8266: no tracking
        bool        hasTemp      = false;  ///< ESP32: yes; ESP8266: no sensor
        bool        hasChipRev   = false;  ///< ESP32: yes; ESP8266: not reported
    };

    /** @brief Fills @p out with the current figures. Static: no portal
     *  instance needed; safe from any task. */
    static void systemStats(SystemStats& out);

    /**
     * @brief Sets the project metadata served at /project.
     *
     * @note Setup-only: call before begin(), from the main task. Stores the
     *       caller-owned pointers (no copy); not safe to call concurrently with
     *       request handling.
     *
     * @param name Project name.  @param version Version string.
     * @param desc Short description.  @param year Year string.
     * @param author Author string.
     */
    void setProject(const char* name, const char* version,
                    const char* desc, const char* year,
                    const char* author);

protected:
    // -------------------------------------------------------------------------
    // Overridable Status page (default: interface-independent system info)
    // -------------------------------------------------------------------------

    /**
     * @brief Returns the HTML for the Status page. Default: a generic system
     *        info page. Override to show a project-specific Status page.
     */
    virtual const char* statusPageHtml() const;

    /**
     * @brief Fills @p buf with the Status JSON. Default: uptime, heap, chip,
     *        flash, reset reason — no network assumptions. Override to add
     *        IP/MAC/link from the interface the project actually has.
     * @return true on success.
     */
    virtual bool statusJson(char* buf, size_t len) const;

    /**
     * @brief Hook for the subclass to register its project-specific pages.
     *
     * Called by begin() after the common routes are set up. Default: no-op
     * (a bare AsyncConfigPortal still serves Status + Other + system routes).
     */
    virtual void registerRoutes() {}

    // -------------------------------------------------------------------------
    // Shared helpers available to subclasses
    // -------------------------------------------------------------------------

    /**
     * @brief Checks digest auth on a request; sends a challenge if it fails.
     * @return true if authenticated, false if a challenge was sent (caller
     *         must return immediately).
     */
    bool requireAuth(AsyncWebServerRequest* req) const;

    /**
     * @brief Whether a request passes the OriginCheck (see setOriginCheck()).
     *
     * The server-wide middleware already applies it to every route; an upload
     * handler set up directly on server() calls it for each chunk, since
     * upload data arrives before the middleware runs.
     *
     * @param log Log a refusal (pass false for the chunks, true once).
     */
    bool originAllowed(AsyncWebServerRequest* req, bool log = true) const;

    /** @brief The underlying server, for advanced subclass needs. */
    AsyncWebServer& server() { return _server; }

    /** @brief The auth store (valid after begin()). */
    HttpDigestAuth* auth() { return _auth; }

private:
    // -------------------------------------------------------------------------
    // Internal page registry
    // -------------------------------------------------------------------------

    struct PageEntry {
        const char* path  = nullptr;
        const char* label = nullptr;
        int8_t      order = MENU_HIDDEN;
    };

    static constexpr size_t  BACKUPDATA_LEN  = CONFIG_PORTAL_BACKUPDATA_LEN;
    static constexpr size_t  BACKUPDATA_SIZE = BACKUPDATA_LEN + 1;
    static constexpr size_t  SECTION_FIELDS_LEN  = CONFIG_PORTAL_SECTION_FIELDS_LEN;
    static constexpr size_t  SECTION_FIELDS_SIZE = SECTION_FIELDS_LEN + 1;
    static constexpr uint8_t MAX_BACKUP_SECTIONS =
        CONFIG_PORTAL_MAX_BACKUP_SECTIONS;

    struct BackupSection {
        const char*   title       = nullptr;
        const char*   backupPath  = nullptr;
        const char*   restorePath = nullptr;
        FieldProvider fields;
        int8_t        order       = MENU_NORMAL;
    };

    BackupSection _backupSections[MAX_BACKUP_SECTIONS];
    uint8_t       _backupCount = 0;

    static constexpr uint8_t MAX_RESET_HANDLERS =
        CONFIG_PORTAL_MAX_RESET_HANDLERS;

    struct ResetTarget {
        const char* what = nullptr;
        ResetFn     fn;
    };

    ResetTarget _resetTargets[MAX_RESET_HANDLERS];
    uint8_t     _resetCount = 0;

    void _handleBackupData(AsyncWebServerRequest* req) const;

    // -------------------------------------------------------------------------
    // System route handlers
    // -------------------------------------------------------------------------

    void _registerSystemRoutes();
    void _handleMenu(AsyncWebServerRequest* req) const;
    void _handleProject(AsyncWebServerRequest* req) const;
    void _handleStatusData(AsyncWebServerRequest* req) const;

    /** @brief Registers the built-in Other page (OTA/restart/factory reset/password). */
    void _registerOtherPage();

    /** @brief Adds a menu entry to the ordered registry (if not hidden).
     *  @return false if the registry is full. */
    bool _addMenuEntry(const char* path, const char* label, int8_t order);

    /** @brief Reboots via a short-lived task so the HTTP response flushes
     *  first, calling onBeforeRestart() on the way. */
    void _scheduleRestart(RestartReason reason);

    /** @brief The restart itself, after the flush delay: the callback, then
     *  ESP.restart(). */
    void _restartNow();

#if ACP_DETAIL_LOW_HEAP_GUARD
    // ---- Low-heap guard (detail/load_config.h) ------------------------------
    static uint32_t _largestFreeBlock();
    void _refuseLowHeap(AsyncWebServerRequest* req, bool fromScript);
    uint32_t _lowHeapRefused  = 0;   ///< refused since the last log line
    uint32_t _lowHeapLoggedMs = 0;
#endif

#if CONFIG_PORTAL_HOSTED_OTA
    // ---- ESP-Hosted co-processor (AsyncConfigPortalHosted.cpp) --------------

    /// Where an update stands. One at a time; each step starts only from the
    /// state before it, so the contexts that share the work (the upload
    /// handler, the writer task) never run the same step at once. Fetching:
    /// the writer task downloads the image instead of an upload bringing it.
    enum class HState : uint8_t { Idle, Receiving, Fetching, Writing, Activating, Failed };

    /// The "hosted" object _hostedJson() appends to /firmware, over the closing
    /// brace of the object before it. %s: started, slave, target, update,
    /// state, err, target again; %lu: the host version, done, total, the host
    /// version again.
    static constexpr char HOSTED_JSON_FMT[] =
        ",\"hosted\":{\"started\":%s,\"host\":\"%lu.%lu.%lu\",\"slave\":\"%s\","
        "\"target\":\"%s\",\"update\":%s,\"state\":\"%s\",\"err\":\"%s\","
        "\"done\":%lu,\"total\":%lu,"
        "\"url\":\"https://espressif.github.io/arduino-esp32/hosted/%s-v%lu.%lu.%lu.bin\"}}";
    /// A version, at its longest: three uint32 in decimal and two dots. The
    /// fields are uint32_t in the core's struct, whatever ESP-Hosted's own
    /// numbering keeps them to, so no narrower width is assumed.
    static constexpr size_t HOSTED_VER_LEN = 3 * 10 + 2;
    /// The co-processor's chip name: hostedGetSlaveTargetName() writes into a
    /// char[20] of its own.
    static constexpr size_t HOSTED_TARGET_LEN = 19;
    /// Longest state name ("activating") and error code ("version_mismatch").
    static constexpr size_t HOSTED_STATE_LEN = 10;
    static constexpr size_t HOSTED_ERR_LEN   = 16;
    /// Longest output, NUL included: the fixed text, two booleans ("false"),
    /// the host version twice and the slave's, the target twice, the state,
    /// the error, and done and total (uint32 each).
    static constexpr size_t HOSTED_JSON_LEN = acp_detail::fmtFixedLen(HOSTED_JSON_FMT)
        + 2 * 5 + 3 * HOSTED_VER_LEN + 2 * HOSTED_TARGET_LEN
        + HOSTED_STATE_LEN + HOSTED_ERR_LEN + 2 * 10 + 1;
    /// Writes go out in blocks of this size — the core's own updater's
    /// (ESP_HostedOTA). Larger blocks are faster with current co-processor
    /// firmware (4 KB: 5.1 s for an image, 2 KB: 8.4 s, measured on a P4 +
    /// C6). But an old firmware — the one an update is most needed for — left
    /// a 4 KB write unanswered, while the core's updater, writing 2 KB at a
    /// time, updated an old firmware without trouble.
    static constexpr size_t HOSTED_BLOCK = 2048;
    /// The image header and app descriptor sit in the first 256 bytes.
    static constexpr size_t HOSTED_HEAD = 256;
    /// Largest upload taken: the request, multipart framing included. An
    /// ESP-Hosted image is ~1.2 MB; the co-processor's partition is smaller
    /// than this anyway, and would refuse a larger image at End.
    static constexpr size_t HOSTED_MAX_UPLOAD = 4u * 1024u * 1024u;
    /// An upload that stops arriving is dropped after this long, and its
    /// buffer freed — checked every HOSTED_WATCH_MS by a timer, so the memory
    /// comes back without anybody opening the page again.
    static constexpr uint32_t HOSTED_IDLE_MS  = 30000;
    static constexpr uint32_t HOSTED_WATCH_MS = 5000;
    /// Between "activating" and the activation: long enough for the page's
    /// next poll to see it and cover itself, since ESP-Hosted resets the host
    /// ~100 ms after the activation (measured) and nothing answers after that.
    static constexpr uint32_t HOSTED_ACTIVATE_DELAY_MS = 1000;
    /// Should an ESP-Hosted version not reset the host itself, the portal does,
    /// this much after the activation.
    static constexpr uint32_t HOSTED_RESTART_FALLBACK_MS = 5000;
    /// The writer task's stack. An upload needs RPCs and ESP-Hosted's start-up
    /// only; a download adds the TLS handshake, which runs on it. Both also run
    /// the onBeforeRestart() callback, so neither is below the restart task's.
    static constexpr uint32_t HOSTED_WRITE_STACK = 4096;
    static constexpr uint32_t HOSTED_FETCH_STACK = 8192;
#if CONFIG_PORTAL_HOSTED_FETCH
    /// The download: the connection and each read wait this long (HTTPClient),
    /// and a download that brings nothing for HOSTED_IDLE_MS is given up.
    static constexpr uint32_t HOSTED_FETCH_TIMEOUT_MS = 15000;
#endif

    std::atomic<uint8_t>   _hState{(uint8_t)HState::Idle};
    const char*            _hErr   = "";       ///< machine code of the last failure
    char                   _hMsg[RESULT_MESSAGE_LEN + 1] = {};   ///< its text, for the answer
    AsyncWebServerRequest* _hOwner = nullptr;  ///< the upload being received
    bool                   _hBusy  = false;    ///< this upload was refused as busy
    uint8_t*               _hImg   = nullptr;  ///< the image, in PSRAM, while it is handled
    size_t                 _hCap   = 0;        ///< size of _hImg
    size_t                 _hLen   = 0;        ///< bytes received into it
    bool                   _hChecked = false;  ///< the head has been checked
    uint32_t               _hSeen  = 0;        ///< millis() of the last chunk
    std::atomic<uint32_t>  _hDone{0};          ///< bytes written to the co-processor
    uint32_t               _hTotal = 0;        ///< bytes to write
    /// Guards the buffer and the receiving state between the upload handler
    /// (AsyncTCP task) and the expiry timer (esp_timer task). The writer task
    /// needs no part of it: nothing else touches the buffer once it writes.
    std::mutex             _hLock;
    bool                   _hFetch = false;    ///< the writer task downloads the image first
    esp_timer_handle_t     _hTimer = nullptr;  ///< the expiry check while receiving

    void _registerHostedRoutes();
    bool _hostedJson(char* out, size_t len);
    const char* _hostedTarget(bool mayAsk);
    void _hostedFail(const char* code, const char* msg);
    void _hostedRelease();
    void _hostedExpire();          ///< takes _hLock
    void _hostedExpireLocked();    ///< with _hLock held
    void _hostedWatch();           ///< arms the expiry timer
    static void _hostedWatchFired(void* self);
    bool _hostedCheckHead(const uint8_t* p, size_t n, const char* target);
    void _hostedChunk(AsyncWebServerRequest* req, size_t index, uint8_t* data,
                      size_t len, bool final);
    void _hostedComplete(AsyncWebServerRequest* req);
    bool _hostedBusyLocked();      ///< another update runs; with _hLock held
    bool _hostedStartWriter(bool fetch);
    static void _hostedWriterTask(void* self);
#if CONFIG_PORTAL_HOSTED_FETCH
    void _hostedFetchRequest(AsyncWebServerRequest* req);
    bool _hostedFetch();           ///< in the writer task
#endif
#endif

    /** @brief Reports the firmware's state at begin() and arms the
     *  confirmation (ESP32). */
    void _beginFirmwareConfirm();
    void _noteRollback();
    void _forgetRollback();
    void _confirmOnRequest(AsyncWebServerRequest* req);


    /** @brief State-changing method (not GET, HEAD or OPTIONS). */
    static bool _changesState(AsyncWebServerRequest* req);


 

    // -------------------------------------------------------------------------
    // State
    // -------------------------------------------------------------------------

    AsyncWebServer  _server;
    OriginCheck     _originCheck = OriginCheck::Strict;
    /// Stylesheet served on /css; nullptr means the built-in one. The macro that
    /// names it lives in ConfigWebPages.h, which this header does not include —
    /// the serving side resolves it instead, so this header stays independent.
    const char*     _css      = nullptr;
    const char*     _cssExtra = nullptr;             ///< appended after it
    const uint8_t*  _favicon     = nullptr;         ///< null: /favicon.ico is 204
    size_t          _faviconLen  = 0;
    const char*     _faviconType = nullptr;
    HttpDigestAuth* _auth = nullptr;
    LogFn           _log;   ///< Optional diagnostic sink; silent if unset.
#if defined(ARDUINO_ARCH_ESP8266)
    Ticker          _restartTicker;   // fires the deferred restart (see _scheduleRestart)
    bool _deferLog(LogLevel level, const char* tag, const char* line) const;
#endif
    RestartFn       _onBeforeRestart;   ///< onBeforeRestart(); empty if unset
    RestartReason   _restartReason = RestartReason::Request;   ///< for _restartNow()
    /// Set by the first _scheduleRestart(): a second request (a double click)
    /// does not run the callback twice.
    std::atomic<bool> _restartScheduled{false};
    uint32_t        _fwConfirmDelayS = 60;   ///< setFirmwareConfirmDelay()
    FirmwareConfirm _fwConfirmBy = FirmwareConfirm::Timer;
    /// Confirmed, or nothing to confirm. Written by the async_tcp task (a
    /// request), the esp_timer task (the timer) and loop() (WhenDue).
    std::atomic<bool> _fwConfirmDone{false};
    bool            _fwJustRolledBack = false;   ///< firmwareJustRolledBack()

    // Set by the OTA upload handler when an image is rejected (wrong project/
    // board marker), read by the completion handler to report the mismatch.
    bool _otaReject = false;
#if CONFIG_PORTAL_HOSTED_OTA
    bool _otaBusy = false;   ///< this upload was refused: a co-processor update runs
#endif

    // OTA marker stream-scan state: the marker may sit anywhere in the image,
    // so we scan every chunk (with a small tail carried across chunk boundaries)
    // and only finalize the update if a matching marker was seen.
    static constexpr size_t OTA_TAIL_KEEP = 64;  ///< bytes kept across boundaries
    bool     _otaMarkerFound = false;
    bool     _otaMarkerMatch = false;
    uint8_t  _otaTail[OTA_TAIL_KEEP];
    size_t   _otaTailLen = 0;

    // OTA integrity (detail/image_crc.h): the CRC the page sent, the CRC of
    // what arrived, and what the completion handler reports — which check
    // failed, or that both passed — so the page can say so.
    uint32_t _otaCrcWant  = 0;
    uint32_t _otaCrc      = 0;
    size_t   _otaLen      = 0;
    uint8_t  _otaHead2    = 0;      ///< byte 2 as sent (ESP8266 rewrites it)
    bool     _otaCrcGiven = false;
    bool     _otaVerified = false;  ///< both checks passed
    uint8_t  _otaCrcBad   = 0;      ///< OTA_CRC_STREAM or OTA_CRC_FLASH
    static constexpr uint8_t OTA_CRC_STREAM = 1;   ///< arrived damaged
    static constexpr uint8_t OTA_CRC_FLASH  = 2;   ///< written damaged
    bool _otaVerifyWritten();

    PageEntry _pages[MAX_PAGES];
    uint8_t   _pageCount = 0;

    // Project metadata (pointers to caller-owned static strings).
    const char* _projName = "Device";
    const char* _projVer  = "0.0.0";
    const char* _projDesc = "Configuration";
    const char* _projYear = "2026";
    const char* _projAuthor = "";
};
