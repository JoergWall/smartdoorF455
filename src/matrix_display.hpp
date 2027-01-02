#pragma once

/**
 * @file matrix_display.hpp
 * @brief Wrapper around the RGB LED matrix display.
 *
 * The MatrixDisplay class initializes the LED panel, renders the clock and user
 * information and provides a safe no-op fallback when the hardware is unavailable.
 * All drawing (clock, weather and animated GIFs) happens on one dedicated display thread;
 * the public trigger methods only update request state and return immediately.
 */

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "config.hpp"
#include "gif_animation.hpp"
#include "solar.hpp"
#include "weather.hpp"
#include "weather_view.hpp"
#include "graphics.h"
#include "led-matrix.h"
#include <ctime>

/**
 * @brief Render time and authentication state on an RGB LED matrix.
 */
class MatrixDisplay
{
public:
    using NameProvider = std::function<std::string()>;

    /**
     * @brief Construct a matrix display renderer.
     * @param config Configuration values for colors, mapping and timing.
     * @param nameProvider Callback used to obtain the currently authenticated user.
     */
    MatrixDisplay(const Config& config, NameProvider nameProvider);

    /**
     * @brief Destroy the display renderer and release the matrix resources.
     */
    ~MatrixDisplay();

    /**
     * @brief Start the display thread and initialize the matrix.
     * @return true when the display is ready or when startup has safely degraded to headless mode.
     */
    bool start();

    /**
     * @brief Stop the display thread and release the matrix.
     */
    void stop();

    /**
     * @brief Play the "authentication successful" animation with the user's name overlaid.
     *        Non-blocking; ignored when animations are disabled or not loaded.
     */
    void showAuthSuccess(const std::string& userName);

    /**
     * @brief Play the "authentication failed" animation.
     *        Non-blocking; ignored when animations are disabled or not loaded.
     */
    void showAuthFailed();

    /**
     * @brief Tell the display whether an authentication attempt is running.
     *
     * Non-blocking. When @p active is true, a running periodic idle animation is cancelled
     * immediately and no new idle animation starts until setAuthenticationActive(false).
     * Authentication result animations are not affected here; the result replaces them.
     */
    void setAuthenticationActive(bool active);

private:
    enum class RequestKind { None, Success, Failed };

    void displayLoop();
    void render();
    void renderAnimation(std::chrono::steady_clock::time_point now);
    void renderClock(std::chrono::steady_clock::time_point now);
    void startWeather();
    void requestAnimation(RequestKind kind, const std::string& overlayName);
    void applyPendingRequests();
    void maybeStartIdleAnimation(std::chrono::steady_clock::time_point now);
    void logDayNightStatus() const;
    void loadAnimations();
    void drawNameOverlay(const std::string& name);
    std::string formatTime(const std::tm& timeinfo, const char* format) const;
    bool loadFonts();

    const Config& config_;
    NameProvider nameProvider_;
    std::atomic<bool> running_{false};

    rgb_matrix::Color clockColor_{};
    rgb_matrix::Color dateColor_{};
    rgb_matrix::Color dayColor_{};
    rgb_matrix::Color usernameColor_{};
    rgb_matrix::Color bgColor_{};
    rgb_matrix::Color outlineColor_{};

    rgb_matrix::Font font6x12_; // shared by clock, date and username lines
    rgb_matrix::Font font4x6_;  // weekday line

    rgb_matrix::RGBMatrix::Options matrixOptions_{};
    rgb_matrix::RuntimeOptions runtimeOptions_{};
    std::string pixelMapperConfig_;
    std::string hardwareMapping_;

    rgb_matrix::FrameCanvas* offscreen_ = nullptr;
    rgb_matrix::RGBMatrix* matrix_ = nullptr;
    int intervalMs_ = 100;
    int lastRenderedMinute_ = -1;      // minute-of-day of the last drawn frame (-1 = nothing drawn yet)
    std::string lastRenderedName_;     // user name shown in the last drawn frame

    // Weather below the clock (optional, weather.weatherforecast). Both are set in start() or empty.
    std::unique_ptr<WeatherService> weather_;
    std::unique_ptr<WeatherView> weatherView_;
    std::chrono::steady_clock::time_point weatherStart_{};
    std::chrono::steady_clock::time_point lastWeatherFrame_{}; // display thread only

    // Animated GIF feedback (optional, matrix_options.animated_gif).
    bool animatedGifEnabled_ = false;
    GifAnimation successAnimation_;
    GifAnimation failedAnimation_;

    // Dedicated display/animation thread. It is the only thread that touches the canvas.
    std::thread displayThread_;
    std::mutex animationMutex_;
    std::condition_variable animationCv_;
    bool displayStop_ = false;                      // guarded by animationMutex_
    RequestKind pendingRequest_ = RequestKind::None; // guarded by animationMutex_
    std::string pendingOverlayName_;                // guarded by animationMutex_
    bool authActiveRequest_ = false;                // guarded by animationMutex_
    bool cancelIdleRequested_ = false;              // guarded by animationMutex_
    bool authenticationActive_ = false;             // display thread only

    const GifAnimation* activeAnimation_ = nullptr; // display thread only
    std::string animationOverlayName_;              // display thread only
    std::chrono::steady_clock::time_point animationStart_{};
    int animationPlayMs_ = 0;                       // display thread only: playback length of the active animation
    bool activeIsIdle_ = false;                     // display thread only: active animation is a periodic idle GIF

    // Periodic daytime/nighttime idle GIF (matrix_options.animated_gif_frequency).
    int idleFrequencyMin_ = 10;
    double latitudeDeg_ = 50.1109;
    double longitudeDeg_ = 8.6821;
    GifAnimation daytimeAnimation_;
    GifAnimation nighttimeAnimation_;
    bool idleEnabled_ = false;                      // set in start() before the display thread runs
    std::chrono::steady_clock::time_point nextIdleAt_{}; // display thread only
    uint64_t animationGeneration_ = 0;              // display thread only: incremented on every (re)start
    uint64_t renderedGeneration_ = 0;               // generation of the last drawn animation frame
    int lastAnimationFrame_ = -1;
    bool animationWasActive_ = false;               // display thread only
};
