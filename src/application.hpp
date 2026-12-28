#pragma once

/**
 * @file application.hpp
 * @brief Main application controller for the smartdoorF455 door-opener.
 *
 * This header defines the orchestration layer that initializes the camera,
 * GPIO sensor, optional MQTT/Telegram integrations and the LED matrix display.
 */

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "config.hpp"
#include "matrix_display.hpp"
#include "presence_trigger.hpp"
#include "PeriodicExecutor.hpp"
#include "RealSenseID/DiscoverDevices.h"
#include "RealSenseID/FaceAuthenticator.h"
#include <mosquitto.h>
#include <opencv2/opencv.hpp>
#include <tgbot/tgbot.h>
#include <wiringPi.h>

class Application;

/**
 * @brief Callback bridge for authentication events emitted by the RealSense ID SDK.
 */
class AuthCallback : public RealSenseID::AuthenticationCallback
{
public:
    /**
     * @brief Construct a callback that forwards results back to the application.
     * @param application Parent application instance.
     */
    explicit AuthCallback(Application& application);

    /**
     * @brief Handle a completed authentication attempt.
     * @param status Result of the authentication process.
     * @param user_id Identifier returned for a recognized user.
     */
    void OnResult(const RealSenseID::AuthenticateStatus status, const char* user_id) override;

    /**
     * @brief Handle authentication hints provided by the SDK.
     * @param hint Hint code returned during processing.
     */
    void OnHint(const RealSenseID::AuthenticateStatus hint) override;

    /**
     * @brief Handle detected faces reported by the SDK.
     * @param faces Faces detected in the current frame.
     * @param ts Timestamp of the detection event.
     */
    void OnFaceDetected(const std::vector<RealSenseID::FaceRect>& faces, const unsigned int ts) override;

private:
    Application& application_;
};

/**
 * @brief Main controller for the smartdoorF455 application lifecycle.
 *
 * The application wires together the camera authenticator, GPIO presence sensor,
 * MQTT/Telegram messaging and LED matrix rendering into one coherent runtime.
 */
class Application
{
public:
    /**
     * @brief Construct a new application instance.
     */
    Application();

    /**
     * @brief Destroy the application and release owned resources.
     */
    ~Application();

    /**
     * @brief Initialize all subsystems from a TOML configuration file.
     * @param configPath Path to the configuration file.
     * @return true when initialization completed successfully, false otherwise.
     */
    bool initialize(const std::string& configPath);

    /**
     * @brief Run the application event loop until interrupted.
     * @return Exit status for the process.
     */
    int run();

    /**
     * @brief React to a presence event from the sensor.
     *
     * Runs on the WiringPi interrupt thread: logs the edge, hands it to the authentication
     * thread and returns immediately.
     * @param wfiStatus WiringPi status information for the event.
     */
    void onPresenceDetected(const WPIWfiStatus& wfiStatus);

    /**
     * @brief Handle the result of an authentication attempt.
     * @param status Authentication result code.
     * @param userId User identifier returned by the camera.
     */
    void recordAttemptResult(const RealSenseID::AuthenticateStatus status, const char* userId);

    void handleAuthenticationResult(const RealSenseID::AuthenticateStatus status, const char* userId);

    /**
     * @brief Send a text message through Telegram when enabled.
     * @param message Message body to send.
     */
    void sendTelegramText(const std::string& message);

private:
    bool initWiringPi();
    bool sensorActive() const;
    void pollPresence();
    void authWorkerLoop();
    void stopAuthWorker();
    void runAuthentication(bool autoRetry);
    void recoverCamera();
    bool initCamera();
    bool initMosquitto();
    bool initTelegram();
    void cleanup();
    /**
     * @brief Publish the door-open pulse.
     * @return true only when the broker accepted the publish; false when MQTT is unavailable.
     *         A failed pulse is dropped, never queued for a later reconnect.
     */
    bool publishDoorOpen();
    void takeSnapshotAndSend();
    void cleanupSnapshots();
    void enqueueNotification(std::function<void()> task);
    void notificationWorkerLoop();
    std::string getLastAuthenticatedName() const;
    void setLastAuthenticatedName(const std::string& name);
    std::string getHomeDirectory() const;
    std::string getSnapshotDirectory() const;

    // libmosquitto callbacks (run on the mosquitto network thread).
    static void onMqttConnect(struct mosquitto* mosq, void* userdata, int rc);
    static void onMqttDisconnect(struct mosquitto* mosq, void* userdata, int rc);
    static void onMqttMessage(struct mosquitto* mosq, void* userdata, const struct mosquitto_message* message);
    void handleMqttConnect(struct mosquitto* mosq, int rc);
    void handleMqttMessage(const struct mosquitto_message* message);

    // Home Assistant MQTT integration (discovery, availability, events, heartbeat).
    bool haActive() const;
    bool publishMqtt(const std::string& topic, const std::string& payload, int qos, bool retain);
    void publishHaDiscovery();
    void publishHaEvent(const std::string& event, const std::string& user, const std::string& status);
    void publishHaHealth();
    void heartbeatLoop();
    void stopHeartbeat();
    int countSnapshots() const;

    Config config_;
    std::unique_ptr<RealSenseID::FaceAuthenticator> authenticator_;
    RealSenseID::DeviceInfo deviceInfo_{};
    RealSenseID::SerialConfig serialConfig_{};
    std::string serialPort_;

    std::unique_ptr<MatrixDisplay> matrixDisplay_;
    // Declared before bot_ so it outlives the Bot, which keeps a reference to it.
    std::unique_ptr<TgBot::CurlHttpClient> httpClient_;
    std::unique_ptr<TgBot::Bot> bot_;

    std::atomic<bool> interruptRequested_{false};
    mutable std::mutex lastAuthenticatedNameMutex_;
    mutable std::string lastAuthenticatedName_;
    std::chrono::steady_clock::time_point nameSetTime_ = std::chrono::steady_clock::now();
    static constexpr int NAME_DISPLAY_TIMEOUT_SEC = 5; // Display authenticated name for 5 seconds

    // Authentication thread: runs every attempt, so the WiringPi interrupt thread stays free and
    // no sensor edge is missed while an attempt or a lockout is active.
    std::thread authThread_;
    std::mutex triggerMutex_;
    std::condition_variable triggerCv_;
    PresenceTrigger trigger_;   // guarded by triggerMutex_
    bool authStop_ = false;     // guarded by triggerMutex_
    PeriodicExecutor presenceWatcher_; // polls the sensor level; never runs an attempt itself

    std::atomic<int> consecutiveAuthCallFailures_{0}; // written on the authentication thread, read by the heartbeat thread
    static constexpr int AUTH_FAILURE_WARN_THRESHOLD = 3;
    int cameraReconnectFailures_ = 0;                  // authentication thread only
    std::atomic<long long> authCallStartedMs_{0};      // steady-clock ms when Authenticate() started, 0 = idle
    std::atomic<bool> fatalExit_{false};               // set to exit with EXIT_FAILURE for a systemd restart
    bool wiringPiInitialized_ = false;                 // GPIO interrupt registered
    std::atomic<bool> cameraConnected_{false};         // authenticator connected; safe to read from the heartbeat thread

    bool useTelegram_ = false;
    bool sendSnapshot_ = false;
    bool useMosquitto_ = false;
    long chatId_ = 0;
    std::string botToken_;
    std::string topicDoor_;
    std::string topicControl_;
    std::string mqttClientId_;
    std::string mqttUsername_;
    std::string mqttPassword_;
    struct mosquitto* mosq_ = nullptr;
    bool mqttLoopStarted_ = false;
    std::atomic<bool> mqttConnected_{false};

    // Home Assistant integration (optional [home_assistant] section; active only when MQTT is enabled).
    bool haEnabled_ = true;
    std::string haDiscoveryPrefix_ = "homeassistant";
    std::string haBaseTopic_ = "smartdoorF455";
    std::string haDeviceName_ = "SmartDoor F455";
    int haHeartbeatIntervalS_ = 60;
    std::string haStatusTopic_;
    std::string haEventTopic_;
    std::string haAuthEventTopic_;
    std::string haLastUserTopic_;
    std::string haHealthTopic_;
    std::chrono::steady_clock::time_point startTime_ = std::chrono::steady_clock::now();
    std::thread heartbeatThread_;
    std::mutex heartbeatMutex_;
    std::condition_variable heartbeatCv_;
    bool heartbeatStop_ = false;

    // Snapshot retention (0 disables the respective limit).
    int snapshotMaxFiles_ = 200;
    int snapshotRetentionDays_ = 0;

    // Background worker that runs Telegram/snapshot I/O off the authentication thread,
    // so a slow or hanging network send never delays presence handling / reauthentication.
    std::thread notificationThread_;
    std::mutex notificationMutex_;
    std::condition_variable notificationCv_;
    std::deque<std::function<void()>> notificationQueue_;
    bool notificationStop_ = false;
    static constexpr std::size_t MAX_PENDING_NOTIFICATIONS = 8;
    static constexpr int TELEGRAM_TIMEOUT_SEC = 10;

    int gpioSensorPin_ = 0;
    int gpioSensorPull_ = 0;
    int gpioSensorEdge_ = INT_EDGE_FALLING;
    int waitTimeUntilReauth_ = 3;
    int currentLockoutSec_ = 3;
    bool lastAttemptHasResult_ = false;
    RealSenseID::AuthenticateStatus lastAttemptStatus_ = RealSenseID::AuthenticateStatus::NoFaceDetected;
    std::string lastAttemptUserId_;

    AuthCallback authCallback_;

    bool cleanedUp_ = false;

    static Application* instance_;
    static void signalHandler(int signum);

    friend void presenceDetectedCallback(struct WPIWfiStatus wfiStatus, void* userdata);
};

void presenceDetectedCallback(struct WPIWfiStatus wfiStatus, void* userdata);
