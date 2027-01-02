#include "matrix_display.hpp"
#include <array>
#include <algorithm>
#include <filesystem>
#include <unistd.h>
#include <iomanip>

/**
 * @file matrix_display.cpp
 * @brief RGB matrix rendering and lifecycle implementation.
 */
#include <iostream>
#include <sstream>
#include <thread>
#include <vector>

namespace {
constexpr int kAnimationTickMs = 20; // render tick while animations are enabled (GIF delays are >= 30 ms)
constexpr int kIdleAnimationMs = 15000; // periodic idle GIF is shown for about 15 seconds (full tour GIF)
constexpr auto kWeatherFrameTime = std::chrono::milliseconds(50); // about 15 to 20 frames per second
constexpr auto kWeatherUpdateInterval = std::chrono::minutes(15); // the weather service has new values every 15 minutes
}

namespace {
std::string resolveFontPath(const std::string& fontFile, const std::string& fontDir)
{
    std::vector<std::filesystem::path> candidates;

    auto addCandidate = [&](const std::filesystem::path& path) {
        if (!path.empty()) {
            candidates.push_back(path);
        }
    };

    // Configured font directory takes precedence when provided.
    if (!fontDir.empty()) {
        addCandidate(std::filesystem::path(fontDir) / fontFile);
    }

    std::error_code ec;
    const std::filesystem::path cwd = std::filesystem::current_path(ec);
    if (!ec) {
        addCandidate(cwd / fontFile);
        addCandidate(cwd / "fonts" / fontFile);
        addCandidate(cwd / ".." / "fonts" / fontFile);
        addCandidate(cwd / ".." / "build" / "external" / "rpi-rgb-led-matrix-src" / "fonts" / fontFile);
        addCandidate(cwd / ".." / ".." / "build" / "external" / "rpi-rgb-led-matrix-src" / "fonts" / fontFile);
        addCandidate(cwd / ".." / ".." / "external" / "rpi-rgb-led-matrix-src" / "fonts" / fontFile);
    }

    std::array<char, 4096> exeBuffer{};
    const ssize_t exeLength = readlink("/proc/self/exe", exeBuffer.data(), exeBuffer.size() - 1);
    if (exeLength > 0) {
        std::filesystem::path exePath(exeBuffer.data(), exeBuffer.data() + exeLength);
        const std::filesystem::path exeDir = exePath.parent_path();
        addCandidate(exeDir / fontFile);
        addCandidate(exeDir / "fonts" / fontFile);
        addCandidate(exeDir / ".." / "fonts" / fontFile);
        addCandidate(exeDir / ".." / "build" / "external" / "rpi-rgb-led-matrix-src" / "fonts" / fontFile);
        addCandidate(exeDir / ".." / ".." / "build" / "external" / "rpi-rgb-led-matrix-src" / "fonts" / fontFile);
        addCandidate(exeDir / ".." / ".." / "external" / "rpi-rgb-led-matrix-src" / "fonts" / fontFile);
    }

    for (const auto& candidate : candidates) {
        std::error_code existsError;
        if (std::filesystem::exists(candidate, existsError) && !existsError) {
            return candidate.string();
        }
    }

    return {};
}
}

MatrixDisplay::MatrixDisplay(const Config& config, NameProvider nameProvider)
    : config_(config), nameProvider_(std::move(nameProvider))
{
    intervalMs_ = config_.getInt("matrix_options.update_interval_ms", 100);
    animatedGifEnabled_ = config_.getBool("matrix_options.animated_gif", false);
    idleFrequencyMin_ = config_.getInt("matrix_options.animated_gif_frequency", 10);
    if (idleFrequencyMin_ < 0) {
        std::cerr << "Config warning: 'matrix_options.animated_gif_frequency' is negative (" << idleFrequencyMin_
                  << "); using 0 (no periodic idle animations)" << std::endl;
        idleFrequencyMin_ = 0;
    }
    latitudeDeg_ = config_.getDouble("matrix_options.latitude", 50.1109);
    longitudeDeg_ = config_.getDouble("matrix_options.longitude", 8.6821);
    if (latitudeDeg_ < -90.0 || latitudeDeg_ > 90.0 || longitudeDeg_ < -180.0 || longitudeDeg_ > 180.0) {
        std::cerr << "Config warning: 'matrix_options.latitude'/'longitude' out of range; using default location" << std::endl;
        latitudeDeg_ = 50.1109;
        longitudeDeg_ = 8.6821;
    }
}

MatrixDisplay::~MatrixDisplay()
{
    stop();
}

bool MatrixDisplay::loadFonts()
{
    const std::string fontDir = config_.getString("matrix_options.font_dir", "");
    const std::string path6x12 = resolveFontPath("6x12.bdf", fontDir);
    const std::string path4x6 = resolveFontPath("4x6.bdf", fontDir);

    const bool ok = !path6x12.empty() && !path4x6.empty() &&
        font6x12_.LoadFont(path6x12.c_str()) &&
        font4x6_.LoadFont(path4x6.c_str());

    if (!ok) {
        std::cerr << "Warning: failed to load matrix fonts; continuing without LED display" << std::endl;
    }
    return ok;
}

std::string MatrixDisplay::formatTime(const std::tm& timeinfo, const char* format) const
{
    std::ostringstream ss;
    ss << std::put_time(&timeinfo, format);
    return ss.str();
}

void MatrixDisplay::loadAnimations()
{
    if (!animatedGifEnabled_) {
        return;
    }
    const int canvasWidth = matrix_->width();
    const int canvasHeight = matrix_->height();
    std::cout << "Animated GIF: canvas " << canvasWidth << "x" << canvasHeight << std::endl;

    const std::string successPath = config_.getString("matrix_options.animgif_file_auth_success", "gif/fips_jumping.gif");
    const std::string failedPath = config_.getString("matrix_options.animgif_file_auth_failed", "gif/fips_closing_door.gif");

    std::string error;
    if (loadGifAnimation(successPath, canvasWidth, canvasHeight, successAnimation_, error)) {
        std::cout << "Animated GIF: loaded auth success animation '" << successAnimation_.path << "': "
                  << successAnimation_.sourceFrames << " frames, " << successAnimation_.sourceWidth << "x"
                  << successAnimation_.sourceHeight << ", duration " << successAnimation_.totalDurationMs << " ms" << std::endl;
    } else {
        std::cerr << "Warning: animated GIF (auth success) not loaded: " << error << "; using normal display" << std::endl;
    }

    if (loadGifAnimation(failedPath, canvasWidth, canvasHeight, failedAnimation_, error)) {
        std::cout << "Animated GIF: loaded auth failed animation '" << failedAnimation_.path << "': "
                  << failedAnimation_.sourceFrames << " frames, " << failedAnimation_.sourceWidth << "x"
                  << failedAnimation_.sourceHeight << ", duration " << failedAnimation_.totalDurationMs << " ms" << std::endl;
    } else {
        std::cerr << "Warning: animated GIF (auth failed) not loaded: " << error << "; using normal display" << std::endl;
    }

    if (idleFrequencyMin_ <= 0) {
        std::cout << "Animated GIF: periodic idle animations disabled (animated_gif_frequency = 0)" << std::endl;
        return;
    }

    const std::string dayPath = config_.getString("matrix_options.animated_gif_daytime_file", "gif/fips_tour_day.gif");
    const std::string nightPath = config_.getString("matrix_options.animated_gif_nighttime_file", "gif/fips_tour_night.gif");

    if (loadGifAnimation(dayPath, canvasWidth, canvasHeight, daytimeAnimation_, error)) {
        std::cout << "Animated GIF: loaded daytime idle animation '" << daytimeAnimation_.path << "': "
                  << daytimeAnimation_.sourceFrames << " frames, " << daytimeAnimation_.sourceWidth << "x"
                  << daytimeAnimation_.sourceHeight << ", duration " << daytimeAnimation_.totalDurationMs << " ms" << std::endl;
    } else {
        std::cerr << "Warning: animated GIF (daytime idle) not loaded: " << error << "; periodic daytime animation skipped" << std::endl;
    }

    if (loadGifAnimation(nightPath, canvasWidth, canvasHeight, nighttimeAnimation_, error)) {
        std::cout << "Animated GIF: loaded nighttime idle animation '" << nighttimeAnimation_.path << "': "
                  << nighttimeAnimation_.sourceFrames << " frames, " << nighttimeAnimation_.sourceWidth << "x"
                  << nighttimeAnimation_.sourceHeight << ", duration " << nighttimeAnimation_.totalDurationMs << " ms" << std::endl;
    } else {
        std::cerr << "Warning: animated GIF (nighttime idle) not loaded: " << error << "; periodic nighttime animation skipped" << std::endl;
    }
}

void MatrixDisplay::logDayNightStatus() const
{
    const std::time_t nowUtc = std::time(nullptr);
    const double elevation = solarElevationDeg(latitudeDeg_, longitudeDeg_, nowUtc);
    std::cout << "Animated GIF: periodic idle animations every " << idleFrequencyMin_ << " min for "
              << kIdleAnimationMs / 1000 << " s; location " << latitudeDeg_ << " N, " << longitudeDeg_
              << " E; solar elevation " << std::fixed << std::setprecision(2) << elevation << " deg -> currently "
              << (elevation > kSunriseElevationDeg ? "daytime" : "nighttime")
              << " (threshold " << kSunriseElevationDeg << " deg)" << std::defaultfloat << std::endl;
}

void MatrixDisplay::maybeStartIdleAnimation(std::chrono::steady_clock::time_point now)
{
    if (!idleEnabled_ || now < nextIdleAt_) {
        return;
    }

    // Schedule the following slot on the fixed cadence (skipping any slots missed while busy).
    const auto interval = std::chrono::minutes(idleFrequencyMin_);
    do {
        nextIdleAt_ += interval;
    } while (nextIdleAt_ <= now);

    const bool daytime = isDaytimeNow(latitudeDeg_, longitudeDeg_);
    const GifAnimation* idle = daytime ? &daytimeAnimation_ : &nighttimeAnimation_;
    if (idle->empty()) {
        std::cerr << "Warning: periodic idle animation (" << (daytime ? "daytime" : "nighttime")
                  << ") not available; keeping the clock display" << std::endl;
        return;
    }

    if (authenticationActive_) {
        // An authentication attempt is running: skip this idle slot.
        std::cout << "Animated GIF: periodic idle slot skipped (authentication active)" << std::endl;
        return;
    }
    if (activeAnimation_ != nullptr && !activeIsIdle_) {
        // An authentication animation is playing: never interrupt it. This idle slot is skipped,
        // so the clock returns normally after the authentication animation and the next idle
        // animation follows the regular cadence.
        std::cout << "Animated GIF: periodic idle slot skipped (authentication animation active)" << std::endl;
        return;
    }
    activeAnimation_ = idle;
    activeIsIdle_ = true;
    animationOverlayName_.clear();
    animationPlayMs_ = kIdleAnimationMs;
    animationStart_ = now;
    ++animationGeneration_;
    std::cout << "Animated GIF: playing periodic " << (daytime ? "daytime" : "nighttime") << " idle animation '"
              << idle->path << "'" << std::endl;
}

void MatrixDisplay::requestAnimation(RequestKind kind, const std::string& overlayName)
{
    if (!animatedGifEnabled_ || !running_.load(std::memory_order_acquire)) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(animationMutex_);
        pendingRequest_ = kind;
        pendingOverlayName_ = overlayName;
    }
    animationCv_.notify_one();
}

void MatrixDisplay::showAuthSuccess(const std::string& userName)
{
    requestAnimation(RequestKind::Success, userName);
}

void MatrixDisplay::showAuthFailed()
{
    requestAnimation(RequestKind::Failed, "");
}

void MatrixDisplay::setAuthenticationActive(bool active)
{
    {
        std::lock_guard<std::mutex> lock(animationMutex_);
        authActiveRequest_ = active;
        if (active) {
            cancelIdleRequested_ = true;
        }
    }
    animationCv_.notify_one();
}

// Display thread only.
void MatrixDisplay::applyPendingRequests()
{
    RequestKind request = RequestKind::None;
    std::string overlay;
    bool cancelIdle = false;
    {
        std::lock_guard<std::mutex> lock(animationMutex_);
        request = pendingRequest_;
        overlay = pendingOverlayName_;
        pendingRequest_ = RequestKind::None;
        pendingOverlayName_.clear();
        authenticationActive_ = authActiveRequest_;
        cancelIdle = cancelIdleRequested_;
        cancelIdleRequested_ = false;
    }

    if (cancelIdle && activeAnimation_ != nullptr && activeIsIdle_) {
        // Authentication started: stop the periodic idle animation right away and return to the clock.
        activeAnimation_ = nullptr;
        activeIsIdle_ = false;
        ++animationGeneration_;
        std::cout << "Animated GIF: periodic idle animation cancelled (authentication started)" << std::endl;
    }

    if (request == RequestKind::None) {
        return;
    }
    const GifAnimation* animation = request == RequestKind::Success ? &successAnimation_ : &failedAnimation_;
    if (animation->empty()) {
        return;
    }
    // Authentication animations always take priority and immediately replace a running animation.
    activeAnimation_ = animation;
    activeIsIdle_ = false;
    animationPlayMs_ = animation->totalDurationMs;
    animationOverlayName_ = overlay;
    animationStart_ = std::chrono::steady_clock::now();
    ++animationGeneration_;
}

void MatrixDisplay::drawNameOverlay(const std::string& name)
{
    if (name.empty()) {
        return;
    }
    const int canvasWidth = offscreen_->width();
    const int canvasHeight = offscreen_->height();

    // Prefer the larger font if the name fits, otherwise the narrow 4x6 font.
    const rgb_matrix::Font* font = &font6x12_;
    auto measure = [&](const rgb_matrix::Font& f) {
        int width = 0;
        for (const unsigned char c : name) {
            width += f.CharacterWidth(c);
        }
        return width;
    };
    int textWidth = measure(font6x12_);
    if (textWidth > canvasWidth) {
        font = &font4x6_;
        textWidth = measure(font4x6_);
    }

    const int stripHeight = font->height() + 2;
    const int stripTop = canvasHeight - stripHeight;
    const int baseline = canvasHeight - 2; // DrawText y is the baseline
    int x = (canvasWidth - textWidth) / 2;
    if (x < 0) {
        x = 0;
    }

    // Dark strip behind the text keeps the name readable over any animation frame.
    for (int y = std::max(0, stripTop); y < canvasHeight; ++y) {
        for (int px = 0; px < canvasWidth; ++px) {
            offscreen_->SetPixel(px, y, 0, 0, 0);
        }
    }

    // 1px dark outline around the glyphs.
    const rgb_matrix::Color outline(0, 0, 0);
    for (int dy = -1; dy <= 1; ++dy) {
        for (int dx = -1; dx <= 1; ++dx) {
            if (dx != 0 || dy != 0) {
                rgb_matrix::DrawText(offscreen_, *font, x + dx, baseline + dy, outline, nullptr, name.c_str(), 0);
            }
        }
    }
    rgb_matrix::DrawText(offscreen_, *font, x, baseline, usernameColor_, nullptr, name.c_str(), 0);
}

void MatrixDisplay::renderAnimation(std::chrono::steady_clock::time_point now)
{
    const GifAnimation* animation = activeAnimation_;
    const std::string& overlay = animationOverlayName_;
    const std::chrono::steady_clock::time_point start = animationStart_;
    const int playMs = animationPlayMs_;
    const bool idle = activeIsIdle_;
    if (animation == nullptr || animation->empty()) {
        return;
    }

    const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(now - start).count();
    if (elapsedMs >= playMs) {
        // Playback finished (one full cycle for auth animations, ~15 s for idle animations):
        // hand back to the clock on the next tick.
        activeAnimation_ = nullptr;
        activeIsIdle_ = false;
        return;
    }

    // Idle animations loop seamlessly until their playback time is over.
    long long positionMs = elapsedMs;
    if (idle && animation->totalDurationMs > 0) {
        positionMs = elapsedMs % animation->totalDurationMs;
    }

    int frameIndex = 0;
    long long acc = 0;
    for (std::size_t i = 0; i < animation->frames.size(); ++i) {
        acc += animation->frames[i].delayMs;
        frameIndex = static_cast<int>(i);
        if (positionMs < acc) {
            break;
        }
    }

    const uint64_t generation = animationGeneration_;
    if (generation == renderedGeneration_ && frameIndex == lastAnimationFrame_) {
        return; // same animation frame still showing
    }
    renderedGeneration_ = generation;
    lastAnimationFrame_ = frameIndex;
    animationWasActive_ = true;

    const GifFrame& frame = animation->frames[static_cast<std::size_t>(frameIndex)];
    const int w = std::min(animation->width, offscreen_->width());
    const int h = std::min(animation->height, offscreen_->height());
    offscreen_->Fill(0, 0, 0);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const std::size_t idx = (static_cast<std::size_t>(y) * animation->width + x) * 3;
            offscreen_->SetPixel(x, y, frame.rgb[idx], frame.rgb[idx + 1], frame.rgb[idx + 2]);
        }
    }

    drawNameOverlay(overlay);

    offscreen_ = matrix_->SwapOnVSync(offscreen_);
}

void MatrixDisplay::render()
{
    if (!matrix_ || !offscreen_) {
        return;
    }

    // Always consume pending requests/flags (even with animations disabled) so the
    // display thread never spins on an unconsumed wake-up condition.
    applyPendingRequests();

    if (animatedGifEnabled_) {
        maybeStartIdleAnimation(std::chrono::steady_clock::now());
        if (activeAnimation_ != nullptr) {
            renderAnimation(std::chrono::steady_clock::now());
            // renderAnimation may have ended the animation; if it is still active, skip the clock.
            if (activeAnimation_ != nullptr) {
                return;
            }
        }
        if (animationWasActive_) {
            // Animation just finished: force a clock redraw.
            animationWasActive_ = false;
            lastAnimationFrame_ = -1;
            lastRenderedMinute_ = -1;
            lastRenderedName_.clear();
        }
    }

    renderClock(std::chrono::steady_clock::now());
}

void MatrixDisplay::renderClock(std::chrono::steady_clock::time_point steadyNow)
{
    auto now = std::chrono::system_clock::now();
    std::time_t in_time_t = std::chrono::system_clock::to_time_t(now);
    std::tm timeinfo;
#if defined(_WIN32)
    localtime_s(&timeinfo, &in_time_t);
#else
    localtime_r(&in_time_t, &timeinfo);
#endif

    // The clock only shows HH:MM, so the frame content changes once per minute
    // (a minute change also covers day/date rollover) or when the shown user
    // name changes. Skip the redraw and swap otherwise, unless the weather animation
    // needs its next frame.
    const int minuteOfDay = timeinfo.tm_hour * 60 + timeinfo.tm_min;
    const std::string userName = nameProvider_();
    const bool weatherFrameDue = weatherView_ && steadyNow - lastWeatherFrame_ >= kWeatherFrameTime;
    if (minuteOfDay == lastRenderedMinute_ && userName == lastRenderedName_ && !weatherFrameDue) {
        return;
    }
    lastRenderedMinute_ = minuteOfDay;
    lastRenderedName_ = userName;

    offscreen_->Fill(bgColor_.r, bgColor_.g, bgColor_.b);
    rgb_matrix::DrawText(offscreen_, font6x12_, 0, 7, clockColor_, nullptr, formatTime(timeinfo, "%H:%M").c_str(), 0);
    rgb_matrix::DrawText(offscreen_, font4x6_, 0, 13, dayColor_, nullptr, formatTime(timeinfo, "%A").c_str(), 0);
    rgb_matrix::DrawText(offscreen_, font6x12_, 0, 21, dateColor_, nullptr, formatTime(timeinfo, "%d.%m").c_str(), 0);

    if (weatherView_) {
        lastWeatherFrame_ = steadyNow;
        const double seconds = std::chrono::duration<double>(steadyNow - weatherStart_).count();
        weatherView_->draw(*offscreen_, weather_->latest(), timeinfo, seconds, userName.empty());
    }

    if (!userName.empty()) {
        rgb_matrix::DrawText(offscreen_, font6x12_, 0, 29, usernameColor_, nullptr, userName.c_str(), 0);
    }

    offscreen_ = matrix_->SwapOnVSync(offscreen_);
}

void MatrixDisplay::startWeather()
{
    if (!config_.getBool("weather.weatherforecast", false)) {
        return;
    }
    const auto location = readWeatherLocation(config_);
    if (!location) {
        std::cerr << "Config warning: 'weather.weatherlocation' is missing or invalid, e.g. \"50.11, 8.68\"; "
                  << "continuing without weather forecast" << std::endl;
        return;
    }
    if (!WeatherView::fits(matrix_->width(), matrix_->height())) {
        std::cerr << "Warning: the LED matrix is too small for the weather forecast" << std::endl;
        return;
    }
    weather_ = std::make_unique<WeatherService>(*location, kWeatherUpdateInterval);
    weatherView_ = std::make_unique<WeatherView>(font6x12_, font4x6_, readWeatherPageSeconds(config_));
    weatherStart_ = std::chrono::steady_clock::now();
    std::ostringstream position; // own stream: std::cout may still have the number format of another message
    position << std::fixed << std::setprecision(2) << location->latitude << ", longitude " << location->longitude;
    std::cout << "Weather: forecast from open-meteo.com for latitude " << position.str() << ", every "
              << kWeatherUpdateInterval.count() << " min" << std::endl;
    weather_->start();
}

bool MatrixDisplay::start()
{
    if (running_.load(std::memory_order_acquire)) {
        return true;
    }

    auto clockColor = config_.getColor("matrix_options.clock_color", {255, 28, 0});
    auto dateColor = config_.getColor("matrix_options.date_color", {255, 28, 0});
    auto dayColor = config_.getColor("matrix_options.day_color", {255, 28, 0});
    auto usernameColor = config_.getColor("matrix_options.username_color", {255, 0, 255});
    auto bgColor = config_.getColor("matrix_options.bg_color", {0, 0, 0});
    auto outlineColor = config_.getColor("matrix_options.outline_color", {0, 0, 0});

    clockColor_ = rgb_matrix::Color(clockColor[0], clockColor[1], clockColor[2]);
    dateColor_ = rgb_matrix::Color(dateColor[0], dateColor[1], dateColor[2]);
    dayColor_ = rgb_matrix::Color(dayColor[0], dayColor[1], dayColor[2]);
    usernameColor_ = rgb_matrix::Color(usernameColor[0], usernameColor[1], usernameColor[2]);
    bgColor_ = rgb_matrix::Color(bgColor[0], bgColor[1], bgColor[2]);
    outlineColor_ = rgb_matrix::Color(outlineColor[0], outlineColor[1], outlineColor[2]);

    const bool fontsLoaded = loadFonts();
    if (!fontsLoaded) {
        std::cerr << "Continuing without matrix display" << std::endl;
        running_.store(true, std::memory_order_release);
        return true;
    }

    matrixOptions_.led_rgb_sequence = "RBG";
    matrixOptions_.rows = 32;
    matrixOptions_.cols = 64;
    int brightness = config_.getInt("matrix_options.brightness", 80);
    if (brightness < 1 || brightness > 100) {
        const int clamped = std::max(1, std::min(100, brightness));
        std::cerr << "Config warning: 'matrix_options.brightness' value " << brightness
                  << " out of range 1..100; clamped to " << clamped << std::endl;
        brightness = clamped;
    }
    matrixOptions_.brightness = brightness;
    // 0 keeps the library's unthrottled busy-loop refresh; a cap (e.g. 150 Hz)
    // lets the refresh thread sleep between frames and cuts its CPU load.
    // Without disable_busy_waiting the library pads each frame with a busy-wait,
    // which costs MORE CPU than no limit at all; sleeping is precise enough for
    // a clock display, so it is switched on together with the cap.
    matrixOptions_.limit_refresh_rate_hz = config_.getInt("matrix_options.limit_refresh_hz", 0);
    matrixOptions_.disable_busy_waiting = matrixOptions_.limit_refresh_rate_hz > 0;
    pixelMapperConfig_ = config_.getString("matrix_options.pixel_mapper_config", "");
    matrixOptions_.pixel_mapper_config = pixelMapperConfig_.c_str();
    matrixOptions_.disable_hardware_pulsing = true;
    hardwareMapping_ = config_.getString("matrix_options.hardware_mapping", "");
    matrixOptions_.hardware_mapping = hardwareMapping_.c_str();

    matrix_ = rgb_matrix::RGBMatrix::CreateFromOptions(matrixOptions_, runtimeOptions_);
    if (matrix_ == nullptr) {
        std::cerr << "Warning: failed to create RGBMatrix; continuing without LED display" << std::endl;
        running_.store(true, std::memory_order_release);
        return true;
    }

    offscreen_ = matrix_->CreateFrameCanvas();
    if (offscreen_ == nullptr) {
        std::cerr << "Warning: failed to create offscreen canvas; continuing without LED display" << std::endl;
        delete matrix_;
        matrix_ = nullptr;
        running_.store(true, std::memory_order_release);
        return true;
    }

    loadAnimations();
    idleEnabled_ = animatedGifEnabled_ && idleFrequencyMin_ > 0 && (!daytimeAnimation_.empty() || !nighttimeAnimation_.empty());
    if (animatedGifEnabled_ && idleFrequencyMin_ > 0) {
        logDayNightStatus();
        // First periodic idle animation one full interval after startup.
        nextIdleAt_ = std::chrono::steady_clock::now() + std::chrono::minutes(idleFrequencyMin_);
    }
    if (animatedGifEnabled_ && (!successAnimation_.empty() || !failedAnimation_.empty() || idleEnabled_) && intervalMs_ > kAnimationTickMs) {
        // Finer tick so per-frame GIF delays (typically 50 ms) are honoured; unchanged frames are skipped.
        intervalMs_ = kAnimationTickMs;
    }
    startWeather();
    if (weatherView_) {
        intervalMs_ = std::min(intervalMs_, kAnimationTickMs);
    }

    // Force the first tick after (re)start to draw, even within the same minute.
    lastRenderedMinute_ = -1;
    lastRenderedName_.clear();

    {
        std::lock_guard<std::mutex> lock(animationMutex_);
        displayStop_ = false;
        pendingRequest_ = RequestKind::None;
        cancelIdleRequested_ = false;
    }
    running_.store(true, std::memory_order_release);
    displayThread_ = std::thread([this]() { displayLoop(); });
    return true;
}

void MatrixDisplay::displayLoop()
{
    const auto tick = std::chrono::milliseconds(std::max(1, intervalMs_));
    while (true) {
        {
            std::unique_lock<std::mutex> lock(animationMutex_);
            // Wake immediately on a new request, an authentication state change or stop;
            // otherwise tick at the render interval.
            animationCv_.wait_for(lock, tick, [this]() {
                return displayStop_ || pendingRequest_ != RequestKind::None || cancelIdleRequested_ ||
                       authActiveRequest_ != authenticationActive_;
            });
            if (displayStop_) {
                return;
            }
        }
        render();
    }
}

void MatrixDisplay::stop()
{
    if (!running_.load(std::memory_order_acquire)) {
        return;
    }
    running_.store(false, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lock(animationMutex_);
        displayStop_ = true;
    }
    animationCv_.notify_all();
    if (displayThread_.joinable()) {
        displayThread_.join();
    }
    weatherView_.reset();
    weather_.reset(); // cancels a running download
    if (matrix_) {
        matrix_->Clear();
        delete matrix_;
        matrix_ = nullptr;
    }
    offscreen_ = nullptr;
}
