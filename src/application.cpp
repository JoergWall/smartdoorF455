#include "application.hpp"

#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <chrono>

/**
 * @file application.cpp
 * @brief Runtime implementation for the smartdoorF455 application controller.
 */
#include <algorithm>
#include <cstdio>
#include <sstream>
#include <cctype>
#include <csignal>
#include <cstring>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <iostream>
#include <mutex>
#include <thread>
#include <opencv2/opencv.hpp>

Application* Application::instance_ = nullptr;

namespace {
// Minimal sd_notify client (no libsystemd dependency): sends a datagram to NOTIFY_SOCKET.
// Does nothing when the process was not started by systemd with Type=notify.
void sdNotify(const char* state)
{
    const char* path = std::getenv("NOTIFY_SOCKET");
    if (path == nullptr || (path[0] != '/' && path[0] != '@')) {
        return;
    }
    const int fd = ::socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        return;
    }
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    const std::size_t length = std::strlen(path);
    if (length >= sizeof(addr.sun_path)) {
        ::close(fd);
        return;
    }
    std::memcpy(addr.sun_path, path, length);
    if (addr.sun_path[0] == '@') {
        addr.sun_path[0] = '\0'; // abstract namespace socket
    }
    const socklen_t addrLength = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + length);
    ::sendto(fd, state, std::strlen(state), MSG_NOSIGNAL, reinterpret_cast<sockaddr*>(&addr), addrLength);
    ::close(fd);
}

constexpr long long kAuthStuckMs = 120000;      // an Authenticate() call running this long is considered hung
constexpr int kWatchdogPingIntervalS = 30;      // WATCHDOG=1 period (systemd WatchdogSec=180)
constexpr int kMaxCameraReconnectFailures = 2;  // failed reconnects before the service exits for a systemd restart
constexpr int kMaxAuthAttempts = 3;             // initial attempt + up to 2 immediate retries on NoFaceDetected / FaceIsNotFrontal
constexpr int kAuthRetryDelayMs = 250;          // pause between immediate retry attempts
constexpr int kShortLockoutCapSec = 2;          // shorter lockout when only NoFaceDetected / FaceIsNotFrontal occurred
constexpr int kSuccessLockoutSec = 1;           // after Success only a short anti-bounce guard, so the next person can
                                                // authenticate while the success animation is still playing
constexpr int kPresencePollMs = 100;            // sensor level check for people who stay in front of the door

bool isRetryableNoFaceStatus(RealSenseID::AuthenticateStatus status)
{
    return status == RealSenseID::AuthenticateStatus::NoFaceDetected ||
           status == RealSenseID::AuthenticateStatus::FaceIsNotFrontal;
}
} // namespace

namespace {

// RealSense ID results that mean "a face was seen but is not authorized".
bool isUnauthorizedResult(RealSenseID::AuthenticateStatus status)
{
    using S = RealSenseID::AuthenticateStatus;
    switch (status) {
        case S::Forbidden:
        case S::Spoof:
        case S::TooManySpoofs:
        case S::Spoof_2D:
        case S::Spoof_3D:
        case S::Spoof_LR:
        case S::Spoof_Disparity:
        case S::Spoof_Vision:
        case S::Spoof_Surface:
        case S::Spoof_Plane_Disparity:
        case S::Spoof_2D_Right:
            return true;
        default:
            return false;
    }
}

// Device / communication problems rather than a recognition outcome.
bool isDeviceErrorResult(RealSenseID::AuthenticateStatus status)
{
    using S = RealSenseID::AuthenticateStatus;
    switch (status) {
        case S::DeviceError:
        case S::Failure:
        case S::InvalidFeatures:
        case S::Error:
        case S::SerialError:
        case S::SecurityError:
        case S::VersionMismatch:
        case S::CrcError:
            return true;
        default:
            return false;
    }
}

std::string describeAuthStatus(RealSenseID::AuthenticateStatus status)
{
    const char* description = RealSenseID::Description(status);
    return description ? std::string(description) : std::to_string(static_cast<int>(status));
}

std::string toLower(std::string value)
{
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return value;
}

constexpr const char* APP_VERSION = "1.1.0-ha";

std::string jsonEscape(const std::string& value)
{
    std::string out;
    out.reserve(value.size() + 8);
    for (const unsigned char c : value) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out += static_cast<char>(c);
                }
        }
    }
    return out;
}

// ISO-8601 local time with UTC offset, e.g. 2026-12-25T22:15:03+01:00
std::string isoTimestamp()
{
    const std::time_t now = std::time(nullptr);
    std::tm local{};
    localtime_r(&now, &local);
    char base[32] = {};
    char offset[8] = {};
    std::strftime(base, sizeof(base), "%Y-%m-%dT%H:%M:%S", &local);
    std::strftime(offset, sizeof(offset), "%z", &local);
    std::string result(base);
    std::string off(offset);
    if (off.size() == 5) {
        off.insert(3, ":");
    }
    return result + off;
}

std::string trimSlashes(std::string value)
{
    while (!value.empty() && value.front() == '/') value.erase(value.begin());
    while (!value.empty() && value.back() == '/') value.pop_back();
    return value;
}

} // namespace

Application::Application()
    : authCallback_(*this)
{
    instance_ = this;
}

Application::~Application()
{
    cleanup();
    if (instance_ == this) {
        instance_ = nullptr;
    }
}

/**
 * @brief Initialize the application from a TOML configuration file.
 * @param configPath Path to the configuration file.
 * @return true when all subsystems could be initialized.
 */
bool Application::initialize(const std::string& configPath)
{
    std::string error;
    if (!config_.loadFile(configPath, error)) {
        std::cerr << error << std::endl;
        return false;
    }

    useTelegram_ = config_.getBool("telegram.use_telegram", false);
    sendSnapshot_ = config_.getBool("telegram.send_snapshot", false);
    botToken_ = config_.getString("telegram.bot_token", "");
    chatId_ = config_.getLong("telegram.chat_id", 0);
    gpioSensorPin_ = config_.getInt("raspi.gpio_sensor_pin", 0);
    gpioSensorPull_ = config_.getInt("raspi.gpio_sensor_pull", 0);
    waitTimeUntilReauth_ = config_.getInt("raspi.wait_time_until_reauthentication", 3);
    currentLockoutSec_ = waitTimeUntilReauth_;
    useMosquitto_ = config_.getBool("mosquitto.use_mosquitto", false);
    topicDoor_ = config_.getString("mosquitto.topic_door", "");
    topicControl_ = config_.getString("mosquitto.topic_control", "");

    // Home Assistant integration (all keys optional).
    haEnabled_ = config_.getBool("home_assistant.enabled", true);
    haDiscoveryPrefix_ = trimSlashes(config_.getString("home_assistant.discovery_prefix", "homeassistant"));
    haBaseTopic_ = trimSlashes(config_.getString("home_assistant.base_topic", "smartdoorF455"));
    haDeviceName_ = config_.getString("home_assistant.device_name", "SmartDoor F455");
    haHeartbeatIntervalS_ = config_.getInt("home_assistant.heartbeat_interval_s", 60);
    if (haDiscoveryPrefix_.empty()) haDiscoveryPrefix_ = "homeassistant";
    if (haBaseTopic_.empty()) haBaseTopic_ = "smartdoorF455";
    if (haHeartbeatIntervalS_ < 0) {
        std::cerr << "Config warning: 'home_assistant.heartbeat_interval_s' must be >= 0 (0 = disabled); using 60" << std::endl;
        haHeartbeatIntervalS_ = 60;
    } else if (haHeartbeatIntervalS_ > 0 && haHeartbeatIntervalS_ < 10) {
        std::cerr << "Config warning: 'home_assistant.heartbeat_interval_s' below minimum 10; using 10" << std::endl;
        haHeartbeatIntervalS_ = 10;
    }
    haStatusTopic_ = haBaseTopic_ + "/status";
    haEventTopic_ = haBaseTopic_ + "/event";
    haAuthEventTopic_ = haBaseTopic_ + "/auth_event";
    haLastUserTopic_ = haBaseTopic_ + "/last_user";
    haHealthTopic_ = haBaseTopic_ + "/health";
    startTime_ = std::chrono::steady_clock::now();

    // Sensor edge: the logs show that authentication is triggered on the falling edge
    // (edge=1) of the pull-up wired reflex sensor; the rising edge is the person leaving.
    // Default "falling"; "rising" and "both" (legacy behaviour) remain selectable.
    const std::string edge = toLower(config_.getString("raspi.gpio_sensor_edge", "falling"));
    if (edge == "falling") {
        gpioSensorEdge_ = INT_EDGE_FALLING;
    } else if (edge == "rising") {
        gpioSensorEdge_ = INT_EDGE_RISING;
    } else if (edge == "both") {
        gpioSensorEdge_ = INT_EDGE_BOTH;
    } else {
        std::cerr << "Config warning: 'raspi.gpio_sensor_edge' has unknown value '" << edge
                  << "'; using 'falling'" << std::endl;
        gpioSensorEdge_ = INT_EDGE_FALLING;
    }

    // MQTT client id and optional credentials. [mqtt] is accepted as an alias for [mosquitto].
    mqttClientId_ = config_.getString("mosquitto.client_id", "");
    if (mqttClientId_.empty()) {
        mqttClientId_ = config_.getString("mqtt.client_id", "");
    }
    if (mqttClientId_.empty()) {
        mqttClientId_ = "smartdoorF455";
    }
    mqttUsername_ = config_.getOptionalString("mosquitto.username").value_or(
        config_.getOptionalString("mqtt.username").value_or(""));
    mqttPassword_ = config_.getOptionalString("mosquitto.password").value_or(
        config_.getOptionalString("mqtt.password").value_or(""));

    // Snapshot retention.
    snapshotMaxFiles_ = config_.getInt("snapshots.max_snapshots", 200);
    snapshotRetentionDays_ = config_.getInt("snapshots.retention_days", 0);
    if (snapshotMaxFiles_ < 0) {
        std::cerr << "Config warning: 'snapshots.max_snapshots' must be >= 0 (0 = unlimited); using 200" << std::endl;
        snapshotMaxFiles_ = 200;
    }
    if (snapshotRetentionDays_ < 0) {
        std::cerr << "Config warning: 'snapshots.retention_days' must be >= 0 (0 = disabled); using 0" << std::endl;
        snapshotRetentionDays_ = 0;
    }

    // B4: the GPIO interrupt is registered at the very end of initialize(), once every
    // subsystem a presence event may use (camera, MQTT, Telegram, display, workers) is ready.
    if (!initCamera()) {
        return false;
    }
    if (useMosquitto_ && !initMosquitto()) {
        return false;
    }
    if (useTelegram_ && !initTelegram()) {
        return false;
    }

    matrixDisplay_ = std::make_unique<MatrixDisplay>(config_, [this]() { return getLastAuthenticatedName(); });
    if (!matrixDisplay_->start()) {
        std::cerr << "Failed to start MatrixDisplay" << std::endl;
        return false;
    }

    // Start the notification worker so Telegram/snapshot I/O runs off the authentication thread.
    notificationThread_ = std::thread([this]() { notificationWorkerLoop(); });

    if (sendSnapshot_) {
        // Apply retention to snapshots left over from previous runs.
        enqueueNotification([this]() { cleanupSnapshots(); });
    }

    if (haActive() && haHeartbeatIntervalS_ > 0) {
        heartbeatThread_ = std::thread([this]() { heartbeatLoop(); });
    }

    authThread_ = std::thread([this]() { authWorkerLoop(); });

    if (!initWiringPi()) {
        return false;
    }

    // With "both" edges the active level is unknown, so there is nothing to poll.
    if (gpioSensorEdge_ != INT_EDGE_BOTH &&
        !presenceWatcher_.start(std::chrono::milliseconds(kPresencePollMs), [this]() { pollPresence(); })) {
        std::cerr << "Warning: presence watcher not started; only new sensor edges trigger authentication" << std::endl;
    }

    return true;
}

/**
 * @brief Enter the main event loop and wait for shutdown.
 * @return Exit code for the process.
 */
int Application::run()
{
    signal(SIGTERM, signalHandler);
    signal(SIGINT, signalHandler);

    sdNotify("READY=1");
    auto lastWatchdogPing = std::chrono::steady_clock::now() - std::chrono::seconds(kWatchdogPingIntervalS);

    while (!interruptRequested_.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(std::chrono::seconds(1));

        const auto now = std::chrono::steady_clock::now();
        if (now - lastWatchdogPing >= std::chrono::seconds(kWatchdogPingIntervalS)) {
            lastWatchdogPing = now;
            // Withhold the ping while an authentication call is hung, so the systemd watchdog
            // (WatchdogSec) restarts the service.
            const long long startedMs = authCallStartedMs_.load(std::memory_order_acquire);
            const long long nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count();
            if (startedMs != 0 && nowMs - startedMs > kAuthStuckMs) {
                std::cerr << "Watchdog: Authenticate() has been running for " << (nowMs - startedMs) / 1000
                          << " s; withholding watchdog ping so systemd restarts the service" << std::endl;
                continue;
            }
            sdNotify("WATCHDOG=1");
        }
    }

    if (fatalExit_.load(std::memory_order_acquire)) {
        std::cerr << "Fatal error, shutting down for a systemd restart." << std::endl;
        sdNotify("STOPPING=1");
        cleanup();
        return EXIT_FAILURE;
    }

    std::cout << "Interrupt received, shutting down." << std::endl;
    sdNotify("STOPPING=1");
    cleanup();
    return 0;
}

/**
 * @brief Release peripherals and stop background services during shutdown.
 */
void Application::cleanup()
{
    if (cleanedUp_) {
        return;
    }
    cleanedUp_ = true;

    // B4: stop GPIO interrupts first so no presence event can fire during teardown.
    if (wiringPiInitialized_) {
        wiringPiISRStop(gpioSensorPin_);
        wiringPiInitialized_ = false;
    }
    // Waits for a running attempt, which still uses the camera, MQTT and the display.
    stopAuthWorker();

    stopHeartbeat();

    // Stop the notification worker before tearing down bot_/other resources it uses.
    {
        std::lock_guard<std::mutex> lock(notificationMutex_);
        notificationStop_ = true;
    }
    notificationCv_.notify_all();
    if (notificationThread_.joinable()) {
        notificationThread_.join();
    }

    if (matrixDisplay_) {
        matrixDisplay_->stop();
    }
    if (useMosquitto_ && mosq_ != nullptr) {
        if (haActive() && mqttConnected_.load(std::memory_order_acquire)) {
            // Clean disconnects suppress the Last Will, so announce "offline" explicitly.
            int mid = 0;
            if (mosquitto_publish(mosq_, &mid, haStatusTopic_.c_str(), 7, "offline", 1, true) == MOSQ_ERR_SUCCESS) {
                for (int i = 0; i < 20 && mosquitto_want_write(mosq_); ++i) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(25));
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
        }
        mosquitto_disconnect(mosq_);
        if (mqttLoopStarted_) {
            mosquitto_loop_stop(mosq_, true);
            mqttLoopStarted_ = false;
        }
        mosquitto_destroy(mosq_);
        mosquitto_lib_cleanup();
        mosq_ = nullptr;
    }
    if (authenticator_) {
        authenticator_->Disconnect();
        authenticator_.reset();
    }
}

// wiringPiISR2() takes the debounce period in MICROseconds: 10000 us = 10 ms.
// Real pulses of the reflex sensor can be as short as 60 ms; repeated edges are handled by PresenceTrigger.
static constexpr unsigned int DEBOUNCE_PERIOD_US = 10000;

bool Application::initWiringPi()
{
    if (gpioSensorPin_ <= 0) {
        std::cerr << "Invalid GPIO sensor pin configured" << std::endl;
        return false;
    }

    if (wiringPiSetupPinType(WPI_PIN_BCM) == -1) {
        std::cerr << "WiringPi failed to initialize GPIO" << std::endl;
        return false;
    }

    pinMode(gpioSensorPin_, INPUT);
    pullUpDnControl(gpioSensorPin_, gpioSensorPull_);
    wiringPiISR2(gpioSensorPin_, gpioSensorEdge_, &presenceDetectedCallback, DEBOUNCE_PERIOD_US, nullptr);
    wiringPiInitialized_ = true;
    return true;
}

bool Application::initCamera()
{
    auto devices = RealSenseID::DiscoverDevices();
    if (devices.empty()) {
        std::cerr << "No RealSenseID devices found" << std::endl;
        return false;
    }

    const auto& device = devices.front();
    if (device.deviceType == RealSenseID::DeviceType::Unknown) {
        std::cerr << "Unknown RealSenseID device type" << std::endl;
        return false;
    }

    deviceInfo_ = device;
    serialPort_ = device.serialPort;
    serialConfig_.port = serialPort_.c_str();

    authenticator_ = std::make_unique<RealSenseID::FaceAuthenticator>(deviceInfo_.deviceType);
    auto connectStatus = authenticator_->Connect(serialConfig_);
    if (connectStatus != RealSenseID::Status::Ok) {
        std::cerr << "Failed connecting to device " << serialPort_ << " status: " << connectStatus << std::endl;
        return false;
    }

    auto config = config_.getDeviceConfig();
    auto status = authenticator_->SetDeviceConfig(config);
    if (status != RealSenseID::Status::Ok) {
        std::cerr << "Failed to set device config: " << status << std::endl;
        return false;
    }
    cameraConnected_.store(true, std::memory_order_release);
    return true;
}

void Application::onMqttConnect(struct mosquitto* mosq, void* userdata, int rc)
{
    if (userdata) {
        static_cast<Application*>(userdata)->handleMqttConnect(mosq, rc);
    }
}

void Application::onMqttDisconnect(struct mosquitto*, void* userdata, int rc)
{
    if (userdata) {
        static_cast<Application*>(userdata)->mqttConnected_.store(false, std::memory_order_release);
    }
    if (rc != 0) {
        std::cerr << "MQTT: disconnected unexpectedly (rc=" << rc << "); reconnecting automatically" << std::endl;
    }
}

void Application::onMqttMessage(struct mosquitto*, void* userdata, const struct mosquitto_message* message)
{
    if (userdata) {
        static_cast<Application*>(userdata)->handleMqttMessage(message);
    }
}

void Application::handleMqttConnect(struct mosquitto* mosq, int rc)
{
    if (rc != 0) {
        mqttConnected_.store(false, std::memory_order_release);
        std::cerr << "MQTT: connection refused by broker (rc=" << rc << ": " << mosquitto_connack_string(rc) << ")" << std::endl;
        return;
    }

    mqttConnected_.store(true, std::memory_order_release);
    std::cout << "MQTT: connected to broker as '" << mqttClientId_ << "'" << std::endl;

    // (Re-)subscribe on every successful connect so subscriptions survive reconnects.
    if (!topicDoor_.empty() && mosquitto_subscribe(mosq, nullptr, topicDoor_.c_str(), 0) != MOSQ_ERR_SUCCESS) {
        std::cerr << "MQTT: failed to subscribe to topic_door '" << topicDoor_ << "'" << std::endl;
    }
    if (!topicControl_.empty() && mosquitto_subscribe(mosq, nullptr, topicControl_.c_str(), 0) != MOSQ_ERR_SUCCESS) {
        std::cerr << "MQTT: failed to subscribe to topic_control '" << topicControl_ << "'" << std::endl;
    }

    if (haActive()) {
        publishMqtt(haStatusTopic_, "online", 1, true);
        publishHaDiscovery();
        publishHaHealth();
        std::cout << "Home Assistant: availability 'online', discovery and heartbeat published (base topic '"
                  << haBaseTopic_ << "')" << std::endl;
    }

    // Door-open pulses are never queued while disconnected: a delayed "open" after a reconnect
    // could unlock the door when nobody is standing there any more.
}

void Application::handleMqttMessage(const struct mosquitto_message* message)
{
    if (!message) {
        return;
    }
    const std::string topic = message->topic ? message->topic : "";
    std::string payload;
    if (message->payload && message->payloadlen > 0) {
        const int length = std::min(message->payloadlen, 200);
        payload.assign(static_cast<const char*>(message->payload), static_cast<std::size_t>(length));
    }
    // Informational only: incoming messages (e.g. on topic_control) are logged, behaviour is unchanged.
    std::cout << "MQTT: message on '" << topic << "': " << payload << std::endl;
}

bool Application::initMosquitto()
{
    if (topicDoor_.empty() || topicControl_.empty()) {
        std::cerr << "Mosquitto topics are not configured" << std::endl;
        return false;
    }

    mosquitto_lib_init();
    mosq_ = mosquitto_new(mqttClientId_.c_str(), true, this);
    if (!mosq_) {
        std::cerr << "Failed to create mosquitto client" << std::endl;
        return false;
    }

    if (!mqttUsername_.empty()) {
        if (mosquitto_username_pw_set(mosq_, mqttUsername_.c_str(),
                                      mqttPassword_.empty() ? nullptr : mqttPassword_.c_str()) != MOSQ_ERR_SUCCESS) {
            std::cerr << "Failed to set mosquitto username/password" << std::endl;
            return false;
        }
    } else if (!mqttPassword_.empty()) {
        std::cerr << "Config warning: MQTT password set without username; credentials ignored" << std::endl;
    }

    mosquitto_connect_callback_set(mosq_, &Application::onMqttConnect);
    mosquitto_disconnect_callback_set(mosq_, &Application::onMqttDisconnect);
    mosquitto_message_callback_set(mosq_, &Application::onMqttMessage);
    mosquitto_reconnect_delay_set(mosq_, 1, 30, true);

    if (haActive()) {
        // Last Will: broker publishes retained "offline" if the connection drops unexpectedly.
        const int willRc = mosquitto_will_set(mosq_, haStatusTopic_.c_str(), 7, "offline", 1, true);
        if (willRc != MOSQ_ERR_SUCCESS) {
            std::cerr << "MQTT: failed to set Last Will: " << mosquitto_strerror(willRc) << std::endl;
        }
    }

    std::string host = config_.getString("mosquitto.host", "localhost");
    int port = config_.getInt("mosquitto.port", 1883);
    int keepalive = config_.getInt("mosquitto.keepalive", 60);

    // Asynchronous connect + network thread: the loop keeps the connection alive (keepalive),
    // reconnects automatically with backoff and dispatches incoming messages.
    const int connectRc = mosquitto_connect_async(mosq_, host.c_str(), port, keepalive);
    if (connectRc != MOSQ_ERR_SUCCESS) {
        // Do not abort startup: the door controller should keep running and retry in the background.
        std::cerr << "MQTT: initial connect to " << host << ":" << port << " failed ("
                  << mosquitto_strerror(connectRc) << "); will retry in background" << std::endl;
    }

    const int loopRc = mosquitto_loop_start(mosq_);
    if (loopRc != MOSQ_ERR_SUCCESS) {
        std::cerr << "Failed to start mosquitto network loop: " << mosquitto_strerror(loopRc) << std::endl;
        return false;
    }
    mqttLoopStarted_ = true;

    if (connectRc != MOSQ_ERR_SUCCESS) {
        mosquitto_reconnect_async(mosq_);
    }

    return true;
}

bool Application::initTelegram()
{
    if (botToken_.empty() || chatId_ == 0) {
        std::cerr << "Telegram token or chat_id missing" << std::endl;
        return false;
    }

    // Own an HTTP client with a bounded timeout so a stalled connection cannot hang the
    // notification worker indefinitely. It must outlive bot_, which keeps a reference to it.
    // libcurl client: CURLOPT_TIMEOUT = _timeout and CURLOPT_CONNECTTIMEOUT = 20 s are set per request.
    httpClient_ = std::make_unique<TgBot::CurlHttpClient>();
    httpClient_->_timeout = TELEGRAM_TIMEOUT_SEC;

    bot_ = std::make_unique<TgBot::Bot>(botToken_, *httpClient_);
    try {
        bot_->getApi().sendMessage(chatId_, "smartdoorF455 started ...");
    } catch (const TgBot::TgException& e) {
        // e.g. rate limit or 5xx from api.telegram.org. Telegram is optional; keep bot_ so later
        // notifications can still be sent, and let the door function start.
        std::cerr << "Error sending start message via Telegram: " << e.what()
                  << "; continuing without start message" << std::endl;
    } catch (const std::exception& e) {
        // e.g. boost::system::system_error when api.telegram.org cannot be resolved.
        // Telegram is optional; the door function must still start.
        std::cerr << "Error sending start message via Telegram (network): " << e.what()
                  << "; continuing without start message" << std::endl;
    } catch (...) {
        std::cerr << "Unknown error sending start message via Telegram; continuing without start message" << std::endl;
    }
    return true;
}

// WiringPi interrupt thread: log, remember, wake the authentication thread. Never block here.
void Application::onPresenceDetected(const WPIWfiStatus& wfiStatus)
{
    if (wfiStatus.statusOK != 1) {
        return;
    }

    PresenceTrigger::EdgeAction action;
    {
        std::lock_guard<std::mutex> lock(triggerMutex_);
        action = trigger_.onEdge(PresenceTrigger::Clock::now());
    }
    triggerCv_.notify_one();

    std::string message = std::string("Presence: ") + (wfiStatus.edge == INT_EDGE_RISING ? "rising" : "falling") + " edge, ";
    switch (action) {
        case PresenceTrigger::EdgeAction::Start:
            message += "starting authentication";
            break;
        case PresenceTrigger::EdgeAction::QueuedDuringAuthentication:
            message += "remembered (authentication running)";
            break;
        case PresenceTrigger::EdgeAction::QueuedDuringLockout:
            message += "remembered (lockout active)";
            break;
        case PresenceTrigger::EdgeAction::IgnoredAfterSuccess:
            message += "ignored (anti-bounce guard after success)";
            break;
    }
    std::cout << message + "\n" << std::flush;
}

/**
 * @brief Read the current sensor level.
 * @return true while somebody is in front of the sensor; always false with "both" edges,
 *         because the active level is unknown then.
 */
bool Application::sensorActive() const
{
    if (gpioSensorEdge_ == INT_EDGE_BOTH) {
        return false;
    }
    return digitalRead(gpioSensorPin_) == (gpioSensorEdge_ == INT_EDGE_FALLING ? LOW : HIGH);
}

// PeriodicExecutor thread. A person who stays in front of the sensor causes no new edge, so the
// level is checked instead. Must stay short: the attempt itself runs on the authentication thread.
void Application::pollPresence()
{
    int retry = 0;
    {
        std::lock_guard<std::mutex> lock(triggerMutex_);
        if (!trigger_.onPoll(PresenceTrigger::Clock::now(), sensorActive())) {
            return;
        }
        retry = trigger_.autoRetries();
    }
    triggerCv_.notify_one();
    std::cout << "Presence: somebody is still there, automatic retry " + std::to_string(retry) + "/" +
                     std::to_string(PresenceTrigger::kMaxAutoRetries) + "\n" << std::flush;
}

void Application::authWorkerLoop()
{
    std::unique_lock<std::mutex> lock(triggerMutex_);
    while (!authStop_) {
        if (!trigger_.pending()) {
            triggerCv_.wait(lock, [this]() { return authStop_ || trigger_.pending(); });
            continue;
        }
        const auto readyAt = trigger_.readyAt();
        if (PresenceTrigger::Clock::now() < readyAt) {
            triggerCv_.wait_until(lock, readyAt, [this]() { return authStop_; });
            continue;
        }
        if (!trigger_.begin(sensorActive())) {
            std::cout << "Presence: remembered edge dropped, nobody is there any more" << std::endl;
            continue;
        }
        const bool autoRetry = trigger_.isAutoRetry();
        lock.unlock();

        // Never let an exception escape the thread: std::terminate would stop the door controller.
        try {
            runAuthentication(autoRetry);
        } catch (const std::exception& e) {
            std::cerr << "Authentication attempt failed: " << e.what() << std::endl;
            lastAttemptHasResult_ = false;
            currentLockoutSec_ = waitTimeUntilReauth_;
        } catch (...) {
            std::cerr << "Authentication attempt failed: unknown exception" << std::endl;
            lastAttemptHasResult_ = false;
            currentLockoutSec_ = waitTimeUntilReauth_;
        }
        authCallStartedMs_.store(0, std::memory_order_release);
        if (matrixDisplay_) {
            matrixDisplay_->setAuthenticationActive(false);
        }

        auto outcome = PresenceTrigger::Outcome::Other;
        if (lastAttemptHasResult_ && lastAttemptStatus_ == RealSenseID::AuthenticateStatus::Success) {
            outcome = PresenceTrigger::Outcome::Success;
        } else if (lastAttemptHasResult_ && isRetryableNoFaceStatus(lastAttemptStatus_)) {
            outcome = PresenceTrigger::Outcome::NoUsableFace;
        }

        lock.lock();
        if (trigger_.finish(PresenceTrigger::Clock::now(), outcome, std::chrono::seconds(currentLockoutSec_))) {
            std::cout << "Presence: remembered edge discarded after success" << std::endl;
        }
    }
}

void Application::stopAuthWorker()
{
    presenceWatcher_.stop();
    {
        std::lock_guard<std::mutex> lock(triggerMutex_);
        authStop_ = true;
    }
    triggerCv_.notify_all();
    if (authThread_.joinable()) {
        authThread_.join();
    }
}

// Authentication thread only.
void Application::runAuthentication(bool autoRetry)
{
    lastAttemptHasResult_ = false;
    if (!authenticator_) {
        std::cerr << "No authenticator available" << std::endl;
        currentLockoutSec_ = waitTimeUntilReauth_;
        return;
    }

    // Non-blocking: cancels a running periodic idle animation so the display is free for the result.
    if (matrixDisplay_) {
        matrixDisplay_->setAuthenticationActive(true);
    }

    RealSenseID::Status authCallStatus = RealSenseID::Status::Ok;
    for (int attempt = 0; attempt < kMaxAuthAttempts; ++attempt) {
        if (interruptRequested_.load(std::memory_order_acquire)) {
            return;
        }

        lastAttemptHasResult_ = false;
        lastAttemptUserId_.clear();

        authCallStartedMs_.store(std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count(), std::memory_order_release);
        authCallStatus = authenticator_->Authenticate(authCallback_);
        authCallStartedMs_.store(0, std::memory_order_release);

        if (authCallStatus != RealSenseID::Status::Ok) {
            break;
        }

        if (consecutiveAuthCallFailures_ > 0) {
            std::cout << "Authenticate() succeeded again after " << consecutiveAuthCallFailures_ << " failure(s)" << std::endl;
        }
        consecutiveAuthCallFailures_ = 0;
        cameraReconnectFailures_ = 0;

        if (lastAttemptHasResult_ && isRetryableNoFaceStatus(lastAttemptStatus_) && attempt + 1 < kMaxAuthAttempts) {
            std::cout << "Authentication attempt " << (attempt + 1) << "/" << kMaxAuthAttempts
                      << " returned " << describeAuthStatus(lastAttemptStatus_)
                      << "; retrying in " << kAuthRetryDelayMs << " ms" << std::endl;
            constexpr int kSleepStepMs = 50;
            for (int slept = 0; slept < kAuthRetryDelayMs; slept += kSleepStepMs) {
                if (interruptRequested_.load(std::memory_order_acquire)) {
                    return;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(std::min(kSleepStepMs, kAuthRetryDelayMs - slept)));
            }
            continue;
        }
        break;
    }

    if (interruptRequested_.load(std::memory_order_acquire)) {
        return;
    }

    if (authCallStatus != RealSenseID::Status::Ok) {
        const int failures = ++consecutiveAuthCallFailures_;
        if (matrixDisplay_) {
            matrixDisplay_->showAuthFailed();
        }
        if (haActive()) {
            const char* desc = RealSenseID::Description(authCallStatus);
            publishHaEvent("camera_error", "", desc ? desc : std::to_string(static_cast<int>(authCallStatus)));
        }
        std::cerr << "Authenticate() failed with status " << authCallStatus
                  << " (" << consecutiveAuthCallFailures_ << " consecutive failure(s))" << std::endl;
        if (failures >= AUTH_FAILURE_WARN_THRESHOLD) {
            std::cerr << "WARNING: RealSenseID camera communication failed " << failures
                      << " times in a row; attempting to reconnect the camera" << std::endl;
            recoverCamera();
        }
        currentLockoutSec_ = waitTimeUntilReauth_;
    } else if (lastAttemptHasResult_) {
        handleAuthenticationResult(lastAttemptStatus_, lastAttemptUserId_.c_str());
        if (lastAttemptStatus_ == RealSenseID::AuthenticateStatus::Success) {
            // No penalty after a successful authentication: only a short anti-bounce guard.
            currentLockoutSec_ = std::min(waitTimeUntilReauth_, kSuccessLockoutSec);
        } else if (isRetryableNoFaceStatus(lastAttemptStatus_)) {
            currentLockoutSec_ = std::min(waitTimeUntilReauth_, kShortLockoutCapSec);
        } else {
            // Forbidden, Spoof and other unsuccessful results: full penalty lockout.
            currentLockoutSec_ = waitTimeUntilReauth_;
        }
    } else {
        currentLockoutSec_ = waitTimeUntilReauth_;
    }

    // One photo per person: automatic retries without a usable face would only repeat it.
    const bool repeated = autoRetry && lastAttemptHasResult_ && isRetryableNoFaceStatus(lastAttemptStatus_);
    if (sendSnapshot_ && useTelegram_ && !repeated) {
        // Offload the snapshot + Telegram upload so it never delays reauthentication.
        enqueueNotification([this]() { takeSnapshotAndSend(); });
    }
}

void Application::recoverCamera()
{
    cameraConnected_.store(false, std::memory_order_release);
    if (authenticator_) {
        authenticator_->Disconnect();
        authenticator_.reset();
    }

    if (initCamera()) {
        cameraReconnectFailures_ = 0;
        consecutiveAuthCallFailures_ = 0;
        std::cout << "RealSenseID camera reconnected successfully" << std::endl;
        if (haActive()) {
            publishHaHealth();
        }
        return;
    }

    ++cameraReconnectFailures_;
    std::cerr << "RealSenseID camera reconnect failed (" << cameraReconnectFailures_ << "/"
              << kMaxCameraReconnectFailures << ")" << std::endl;
    if (haActive()) {
        publishHaHealth();
    }
    if (cameraReconnectFailures_ >= kMaxCameraReconnectFailures) {
        std::cerr << "FATAL: RealSenseID camera could not be recovered; exiting so systemd restarts the service" << std::endl;
        fatalExit_.store(true, std::memory_order_release);
        interruptRequested_.store(true, std::memory_order_release);
    }
}

void Application::recordAttemptResult(const RealSenseID::AuthenticateStatus status, const char* userId)
{
    lastAttemptHasResult_ = true;
    lastAttemptStatus_ = status;
    lastAttemptUserId_ = userId ? userId : "";
}

void Application::handleAuthenticationResult(const RealSenseID::AuthenticateStatus status, const char* userId)
{
    if (status == RealSenseID::AuthenticateStatus::Success) {
        setLastAuthenticatedName(userId ? userId : "");
        if (matrixDisplay_) {
            matrixDisplay_->showAuthSuccess(userId ? userId : "");
        }
        bool opened = true;
        if (useMosquitto_) {
            opened = publishDoorOpen();
        }
        const std::string user = userId ? userId : "";
        if (!opened) {
            std::cerr << "Door open FAILED for authenticated user '" << (user.empty() ? "unknown" : user)
                      << "': MQTT door-open pulse was not published" << std::endl;
        }
        if (haActive()) {
            publishHaEvent("authorized", user, "Success");
            publishMqtt(haLastUserTopic_, user, 1, true);
        }
        if (useTelegram_) {
            const std::string who = user.empty() ? "unknown" : user;
            const std::string message = opened
                ? "Door opened for " + who
                : "WARNING: Authenticated " + who + ", but door open FAILED (MQTT disconnected)";
            enqueueNotification([this, message]() { sendTelegramText(message); });
        }
        return;
    }

    if (matrixDisplay_) {
        matrixDisplay_->showAuthFailed();
    }

    const std::string description = describeAuthStatus(status);
    if (haActive()) {
        std::string event = "ignored";
        if (isUnauthorizedResult(status)) {
            const bool spoof = status != RealSenseID::AuthenticateStatus::Forbidden;
            event = spoof ? "spoof" : "unauthorized";
        } else if (isDeviceErrorResult(status)) {
            event = "camera_error";
        } else if (status == RealSenseID::AuthenticateStatus::NoFaceDetected) {
            event = "no_face";
        } else if (status == RealSenseID::AuthenticateStatus::FaceIsNotFrontal) {
            event = "not_frontal";
        }
        publishHaEvent(event, "", description);
    }

    if (isUnauthorizedResult(status)) {
        std::cout << "Authentication rejected: " << description << std::endl;
        if (useTelegram_) {
            const std::string message = "RealSenseID::AuthenticateStatus: unauthorized person tried to access (" + description + ")";
            enqueueNotification([this, message]() { sendTelegramText(message); });
        }
    } else if (isDeviceErrorResult(status)) {
        std::cerr << "Authentication failed due to device/communication error: " << description << std::endl;
    } else {
        // NoFaceDetected, FaceIsNotFrontal, positioning/tilt hints, mask/sunglasses, ...: not an intruder alert.
        std::cout << "Authentication not completed: " << description << std::endl;
    }
}

void Application::sendTelegramText(const std::string& message)
{
    if (!bot_ || chatId_ == 0) {
        return;
    }
    try {
        bot_->getApi().sendMessage(chatId_, message);
    } catch (const TgBot::TgException& e) {
        std::cerr << "Telegram send error: " << e.what() << std::endl;
    } catch (const std::exception& e) {
        std::cerr << "Telegram send error (network): " << e.what() << std::endl;
    } catch (...) {
        std::cerr << "Telegram send error: unknown exception" << std::endl;
    }
}


bool Application::haActive() const
{
    return useMosquitto_ && haEnabled_;
}

bool Application::publishMqtt(const std::string& topic, const std::string& payload, int qos, bool retain)
{
    if (!mosq_) {
        return false;
    }
    const int rc = mosquitto_publish(mosq_, nullptr, topic.c_str(), static_cast<int>(payload.size()),
                                     payload.data(), qos, retain);
    if (rc != MOSQ_ERR_SUCCESS) {
        std::cerr << "MQTT: publish to '" << topic << "' failed: " << mosquitto_strerror(rc) << std::endl;
        return false;
    }
    return true;
}

void Application::publishHaDiscovery()
{
    const std::string device =
        std::string("{\"identifiers\":[\"smartdoorF455\"],\"name\":\"") + jsonEscape(haDeviceName_) +
        "\",\"manufacturer\":\"JoergWall / Intel RealSenseID\",\"model\":\"F455 SmartDoor\",\"sw_version\":\"" +
        APP_VERSION + "\"}";

    struct Entity {
        const char* component;
        const char* objectId;
        const char* name;
        std::string body; // extra fields, leading comma included
    };

    const std::string eventTopic = jsonEscape(haEventTopic_);
    const std::string healthTopic = jsonEscape(haHealthTopic_);
    const std::vector<Entity> entities = {
        {"sensor", "last_event", "Last event",
         ",\"state_topic\":\"" + eventTopic + "\",\"value_template\":\"{{ value_json.event }}\""
         ",\"json_attributes_topic\":\"" + eventTopic + "\",\"icon\":\"mdi:door-open\""},
        {"event", "auth_event", "Authentication event",
         ",\"state_topic\":\"" + jsonEscape(haAuthEventTopic_) + "\""
         ",\"event_types\":[\"authorized\",\"forbidden\",\"spoof\",\"no_face\",\"not_frontal\",\"error\"]"
         ",\"icon\":\"mdi:door\""},
        {"sensor", "last_user", "Last user",
         ",\"state_topic\":\"" + jsonEscape(haLastUserTopic_) + "\",\"icon\":\"mdi:account-check\""},
        {"binary_sensor", "camera_ok", "Camera OK",
         ",\"state_topic\":\"" + healthTopic + "\",\"value_template\":\"{{ 'ON' if value_json.camera_ok else 'OFF' }}\""
         ",\"device_class\":\"connectivity\",\"entity_category\":\"diagnostic\""},
        {"sensor", "auth_failures", "Consecutive auth failures",
         ",\"state_topic\":\"" + healthTopic + "\",\"value_template\":\"{{ value_json.consecutive_auth_failures }}\""
         ",\"icon\":\"mdi:alert-circle-outline\",\"entity_category\":\"diagnostic\""},
        {"sensor", "snapshots", "Snapshots",
         ",\"state_topic\":\"" + healthTopic + "\",\"value_template\":\"{{ value_json.snapshots_count }}\""
         ",\"icon\":\"mdi:camera-burst\",\"entity_category\":\"diagnostic\""},
        {"sensor", "uptime", "Uptime",
         ",\"state_topic\":\"" + healthTopic + "\",\"value_template\":\"{{ value_json.uptime_s }}\""
         ",\"unit_of_measurement\":\"s\",\"device_class\":\"duration\",\"state_class\":\"total_increasing\""
         ",\"entity_category\":\"diagnostic\""},
    };

    for (const auto& entity : entities) {
        const std::string objectId = std::string("smartdoorF455_") + entity.objectId;
        const std::string topic = haDiscoveryPrefix_ + "/" + entity.component + "/smartdoorF455/" + entity.objectId + "/config";
        const std::string payload =
            std::string("{\"name\":\"") + entity.name + "\",\"unique_id\":\"" + objectId + "\"" +
            ",\"availability_topic\":\"" + jsonEscape(haStatusTopic_) + "\"" +
            entity.body +
            ",\"device\":" + device + "}";
        publishMqtt(topic, payload, 1, true);
    }
}

void Application::publishHaEvent(const std::string& event, const std::string& user, const std::string& status)
{
    if (!haActive()) {
        return;
    }
    const std::string payload = std::string("{\"event\":\"") + jsonEscape(event) +
        "\",\"user\":\"" + jsonEscape(user) +
        "\",\"status\":\"" + jsonEscape(status) +
        "\",\"timestamp\":\"" + isoTimestamp() + "\"}";
    publishMqtt(haEventTopic_, payload, 1, true);

    // Dedicated HA event entity: not retained, so HA automations fire on consecutive identical
    // events and are not re-triggered by a retained message when Home Assistant restarts.
    std::string eventType = event;
    if (eventType == "unauthorized") {
        eventType = "forbidden";
    } else if (eventType == "camera_error" || eventType == "ignored") {
        eventType = "error";
    }
    const std::string eventPayload = std::string("{\"event_type\":\"") + jsonEscape(eventType) +
        "\",\"user\":\"" + jsonEscape(user) +
        "\",\"status\":\"" + jsonEscape(status) +
        "\",\"timestamp\":\"" + isoTimestamp() + "\"}";
    publishMqtt(haAuthEventTopic_, eventPayload, 1, false);
}

int Application::countSnapshots() const
{
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path dir = getSnapshotDirectory();
    if (!fs::is_directory(dir, ec)) {
        return 0;
    }
    int count = 0;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        const std::string name = it->path().filename().string();
        if (name.rfind("snapshot_", 0) == 0 && it->path().extension() == ".jpg") {
            ++count;
        }
    }
    return count;
}

void Application::publishHaHealth()
{
    if (!haActive()) {
        return;
    }
    const auto uptime = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::steady_clock::now() - startTime_).count();
    const int failures = consecutiveAuthCallFailures_.load(std::memory_order_relaxed);
    // Uses an atomic flag instead of authenticator_ because the authentication thread may reconnect (reset) it.
    const bool cameraOk = cameraConnected_.load(std::memory_order_acquire) && failures < AUTH_FAILURE_WARN_THRESHOLD;
    const std::string payload = std::string("{\"uptime_s\":") + std::to_string(uptime) +
        ",\"camera_ok\":" + (cameraOk ? "true" : "false") +
        ",\"consecutive_auth_failures\":" + std::to_string(failures) +
        ",\"snapshots_count\":" + std::to_string(countSnapshots()) +
        ",\"timestamp\":\"" + isoTimestamp() + "\"}";
    publishMqtt(haHealthTopic_, payload, 1, true);
}

void Application::heartbeatLoop()
{
    std::unique_lock<std::mutex> lock(heartbeatMutex_);
    while (!heartbeatStop_) {
        // Interruptible wait: shutdown wakes the thread immediately.
        if (heartbeatCv_.wait_for(lock, std::chrono::seconds(haHeartbeatIntervalS_), [this]() { return heartbeatStop_; })) {
            break;
        }
        lock.unlock();
        if (mqttConnected_.load(std::memory_order_acquire)) {
            publishHaHealth();
        }
        lock.lock();
    }
}

void Application::stopHeartbeat()
{
    {
        std::lock_guard<std::mutex> lock(heartbeatMutex_);
        heartbeatStop_ = true;
    }
    heartbeatCv_.notify_all();
    if (heartbeatThread_.joinable()) {
        heartbeatThread_.join();
    }
}

bool Application::publishDoorOpen()
{
    if (!mosq_ || !mqttConnected_.load(std::memory_order_acquire)) {
        std::cerr << "Cannot publish door open message: MQTT not connected; dropping door-open pulse to avoid delayed unlock" << std::endl;
        return false;
    }
    // Publish on the persistent connection maintained by the mosquitto network thread.
    // QoS 0: the pulse is delivered at most once and is never stored by the client library for
    // retransmission after a reconnect. Payload keeps the historical length of 5 bytes
    // ("open" plus the terminating NUL), which the Siedle bridge has always received.
    static const char kOpenPayload[] = "open";
    const int rc = mosquitto_publish(mosq_, nullptr, topicDoor_.c_str(), static_cast<int>(sizeof(kOpenPayload)), kOpenPayload, 0, false);
    if (rc != MOSQ_ERR_SUCCESS) {
        std::cerr << "Cannot publish door open message (" << mosquitto_strerror(rc)
                  << "); dropping door-open pulse to avoid delayed unlock" << std::endl;
        return false;
    }
    return true;
}

void Application::takeSnapshotAndSend()
{
    cv::VideoCapture camera(0, cv::CAP_V4L2);
    if (!camera.isOpened()) {
        std::cerr << "ERROR: Could not open camera for snapshot" << std::endl;
        return;
    }

    const auto snapshotDir = getSnapshotDirectory();
    if (!std::filesystem::exists(snapshotDir)) {
        std::filesystem::create_directories(snapshotDir);
    }

    const auto nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    const std::string snapshotFile = snapshotDir + "/snapshot_" + std::to_string(nowMs) + ".jpg";
    cv::Mat frame;
    // The first frames of a freshly opened V4L2 camera are often empty or badly exposed.
    // Discard warmup frames (~40 ms apart, at most ~400 ms) so auto-exposure/gain can settle,
    // keeping the last non-empty frame.
    constexpr int kWarmupFrames = 10;
    constexpr auto kWarmupPause = std::chrono::milliseconds(40);
    for (int i = 0; i < kWarmupFrames; ++i) {
        cv::Mat candidate;
        if (camera.read(candidate) && !candidate.empty()) {
            frame = candidate;
        }
        if (i + 1 < kWarmupFrames) {
            std::this_thread::sleep_for(std::chrono::milliseconds(kWarmupPause));
        }
    }
    if (frame.empty()) {
        std::cerr << "Snapshot frame empty; no snapshot saved" << std::endl;
        return;
    }
    cv::rotate(frame, frame, cv::ROTATE_90_COUNTERCLOCKWISE);

    bool written = false;
    try {
        written = cv::imwrite(snapshotFile, frame);
    } catch (const cv::Exception& e) {
        std::cerr << "Snapshot write failed: " << e.what() << std::endl;
    }
    std::error_code sizeError;
    const auto fileSize = written ? std::filesystem::file_size(snapshotFile, sizeError) : 0;
    if (!written || sizeError || fileSize == 0) {
        std::cerr << "Snapshot file missing or empty; discarding " << snapshotFile << std::endl;
        std::error_code removeError;
        std::filesystem::remove(snapshotFile, removeError);
        return;
    }

    if (bot_ && chatId_ != 0) {
        try {
            bot_->getApi().sendPhoto(chatId_, TgBot::InputFile::fromFile(snapshotFile, "image/jpeg"));
        } catch (const TgBot::TgException& e) {
            std::cerr << "Error sending Telegram photo: " << e.what() << std::endl;
        } catch (const std::exception& e) {
            std::cerr << "Error sending Telegram photo (network): " << e.what() << std::endl;
        } catch (...) {
            std::cerr << "Error sending Telegram photo: unknown exception" << std::endl;
        }
    }

    cleanupSnapshots();
}

void Application::cleanupSnapshots()
{
    namespace fs = std::filesystem;
    const fs::path snapshotDir = getSnapshotDirectory();
    std::error_code ec;
    if (!fs::is_directory(snapshotDir, ec)) {
        return;
    }

    struct Entry {
        fs::path path;
        fs::file_time_type mtime;
    };
    std::vector<Entry> entries;
    const auto nowFile = fs::file_time_type::clock::now();
    std::size_t removed = 0;

    for (fs::directory_iterator it(snapshotDir, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code entryError;
        const fs::path path = it->path();
        const std::string name = path.filename().string();
        if (name.rfind("snapshot_", 0) != 0 || path.extension() != ".jpg") {
            continue;
        }
        if (!it->is_regular_file(entryError) || entryError) {
            continue;
        }
        const auto size = it->file_size(entryError);
        const auto mtime = it->last_write_time(entryError);
        if (entryError) {
            continue;
        }
        const bool empty = size == 0;
        const bool expired = snapshotRetentionDays_ > 0 &&
            (nowFile - mtime) > std::chrono::hours(24 * snapshotRetentionDays_);
        if (empty || expired) {
            fs::remove(path, entryError);
            if (!entryError) {
                ++removed;
            }
            continue;
        }
        entries.push_back({path, mtime});
    }

    if (snapshotMaxFiles_ > 0 && entries.size() > static_cast<std::size_t>(snapshotMaxFiles_)) {
        std::sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) { return a.mtime > b.mtime; });
        for (std::size_t i = static_cast<std::size_t>(snapshotMaxFiles_); i < entries.size(); ++i) {
            std::error_code removeError;
            fs::remove(entries[i].path, removeError);
            if (!removeError) {
                ++removed;
            }
        }
    }

    if (removed > 0) {
        std::cout << "Snapshot cleanup: removed " << removed << " file(s)" << std::endl;
    }
}

void Application::enqueueNotification(std::function<void()> task)
{
    {
        std::lock_guard<std::mutex> lock(notificationMutex_);
        if (notificationStop_) {
            return;
        }
        // Bound the backlog: if the network is stalling, drop the oldest pending task
        // rather than let work pile up unbounded.
        if (notificationQueue_.size() >= MAX_PENDING_NOTIFICATIONS) {
            notificationQueue_.pop_front();
            std::cerr << "Notification queue full; dropping oldest pending task" << std::endl;
        }
        notificationQueue_.push_back(std::move(task));
    }
    notificationCv_.notify_one();
}

void Application::notificationWorkerLoop()
{
    for (;;) {
        std::function<void()> task;
        {
            std::unique_lock<std::mutex> lock(notificationMutex_);
            notificationCv_.wait(lock, [this]() {
                return notificationStop_ || !notificationQueue_.empty();
            });
            if (notificationStop_ && notificationQueue_.empty()) {
                return;
            }
            task = std::move(notificationQueue_.front());
            notificationQueue_.pop_front();
        }
        // Executed off the authentication thread; blocking network/camera work is safe here.
        // Never let an exception escape the thread: that would call std::terminate and
        // stop the whole door controller (seen with DNS failures: boost::system::system_error).
        try {
            task();
        } catch (const std::exception& e) {
            std::cerr << "Notification task failed: " << e.what() << std::endl;
        } catch (...) {
            std::cerr << "Notification task failed: unknown exception" << std::endl;
        }
    }
}

std::string Application::getLastAuthenticatedName() const
{
    std::lock_guard<std::mutex> lock(lastAuthenticatedNameMutex_);
    
    // Check if timeout has expired (5 seconds)
    const auto now = std::chrono::steady_clock::now();
    const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(now - nameSetTime_);
    
    if (!lastAuthenticatedName_.empty() && elapsed.count() >= NAME_DISPLAY_TIMEOUT_SEC) {
        // Clear the name after timeout
        lastAuthenticatedName_.clear();
        return "";
    }
    
    return lastAuthenticatedName_;
}

void Application::setLastAuthenticatedName(const std::string& name)
{
    std::lock_guard<std::mutex> lock(lastAuthenticatedNameMutex_);
    lastAuthenticatedName_ = name;
    nameSetTime_ = std::chrono::steady_clock::now(); // Record when the name was set
}

std::string Application::getHomeDirectory() const
{
    const char* home = std::getenv("HOME");
    return home ? std::string(home) : std::string(".");
}

std::string Application::getSnapshotDirectory() const
{
    // Set by systemd (StateDirectory=) for the installed service, e.g. /var/lib/smartdoorF455.
    const char* stateDir = std::getenv("STATE_DIRECTORY");
    if (stateDir != nullptr && *stateDir != '\0') {
        return std::string(stateDir) + "/snapshots";
    }
    return getHomeDirectory() + "/smartdoorF455/snapshots";
}

void Application::signalHandler(int signum)
{
    // Async-signal-safe: only touch the atomic flag; no I/O or allocation here.
    (void)signum;
    if (instance_) {
        instance_->interruptRequested_.store(true, std::memory_order_release);
    }
}

void presenceDetectedCallback(struct WPIWfiStatus wfiStatus, void* userdata)
{
    (void)userdata;
    if (Application::instance_) {
        Application::instance_->onPresenceDetected(wfiStatus);
    }
}

AuthCallback::AuthCallback(Application& application)
    : application_(application)
{
}

void AuthCallback::OnResult(const RealSenseID::AuthenticateStatus status, const char* user_id)
{
    application_.recordAttemptResult(status, user_id);
}

void AuthCallback::OnHint(const RealSenseID::AuthenticateStatus hint)
{
    std::cout << "Authentication hint: " << static_cast<int>(hint) << std::endl;
}

void AuthCallback::OnFaceDetected(const std::vector<RealSenseID::FaceRect>& faces, const unsigned int ts)
{
    for (const auto& face : faces) {
        std::cout << "Detected face " << face.x << "," << face.y << " " << face.w << "x" << face.h << " (timestamp " << ts << ")" << std::endl;
    }
}
