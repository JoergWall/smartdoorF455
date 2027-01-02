#pragma once

/**
 * @file weather.hpp
 * @brief Weather data for the idle display, fetched from Open-Meteo (https://open-meteo.com).
 *
 * WeatherService downloads the current weather and the daily forecast on its own thread, so a slow
 * or missing network never delays the display or the door. The parsing helpers are free functions
 * without side effects.
 */

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

class Config;

/** @brief Geographic position in decimal degrees, north and east positive. */
struct GeoPoint
{
    double latitude = 0.0;
    double longitude = 0.0;
};

/**
 * @brief Parse a position such as "48.1, 11.5", "48.1° N, 11.5° E" or "48° 6′ 0″ N, 11° 30′ 0″ E".
 * @return std::nullopt when the text is not a valid position.
 */
std::optional<GeoPoint> parseGeoPoint(const std::string& text);

/**
 * @brief Read weather.weatherlocation, either text for parseGeoPoint() or [latitude, longitude].
 * @return std::nullopt when the option is missing or invalid.
 */
std::optional<GeoPoint> readWeatherLocation(const Config& config);

constexpr double kDefaultWeatherPageSeconds = 6.0;
constexpr double kMinWeatherPageSeconds = 2.0; // the forecast page shows two values in turn
constexpr double kMaxWeatherPageSeconds = 3600.0;

/**
 * @brief Read weather.weatherpagetime: seconds until the display changes between the current
 *        weather and the forecast. Warns and returns the default if the value is out of range.
 */
double readWeatherPageSeconds(const Config& config);

/** @brief Kinds of weather with an animation of their own. */
enum class WeatherKind { Clear, PartlyCloudy, Overcast, Fog, Drizzle, Rain, HeavyRain, Snow, Thunderstorm };

/** @brief Map a WMO weather interpretation code (0..99) to the animation to show. */
WeatherKind weatherKindFromWmoCode(int code);

/** @brief Forecast for one calendar day at the configured position. */
struct DailyForecast
{
    std::string date; // local date, "YYYY-MM-DD"
    WeatherKind kind = WeatherKind::Clear;
    double temperatureMax = 0.0;                 // °C
    double temperatureMin = 0.0;                 // °C
    double windMax = 0.0;                        // km/h
    std::optional<int> precipitationProbability; // percent, not available for every model
};

/** @brief Current weather plus the forecast for the next days. */
struct WeatherReport
{
    WeatherKind kind = WeatherKind::Clear;
    bool isDay = true;
    double temperature = 0.0; // °C
    double windSpeed = 0.0;   // km/h
    std::vector<DailyForecast> days;
};

/**
 * @brief Parse the JSON answer of the Open-Meteo forecast API.
 * @param error Receives a readable reason when the answer is unusable.
 */
std::optional<WeatherReport> parseWeatherReport(const std::string& json, std::string& error);

/** @brief Request URL for a position. It is rounded to two decimals (about 1 km) for privacy. */
std::string weatherRequestUrl(const GeoPoint& position);

/**
 * @brief Downloads the weather regularly on a background thread.
 */
class WeatherService
{
public:
    /**
     * @param position Position to get the weather for.
     * @param updateInterval Time between two downloads.
     */
    WeatherService(const GeoPoint& position, std::chrono::minutes updateInterval);
    ~WeatherService();

    WeatherService(const WeatherService&) = delete;
    WeatherService& operator=(const WeatherService&) = delete;

    void start();

    /** @brief Stop the thread. Cancels a running download. */
    void stop();

    /** @brief The last report, or std::nullopt when there is none or it is too old to be shown. */
    std::optional<WeatherReport> latest() const;

private:
    void run();
    bool update(std::string& error);

    const std::string url_;
    const std::chrono::minutes updateInterval_;

    mutable std::mutex mutex_;
    std::condition_variable wakeUp_;
    std::optional<WeatherReport> report_;                // guarded by mutex_
    std::chrono::steady_clock::time_point reportTime_{}; // guarded by mutex_
    std::atomic<bool> stopping_{false};                  // written with mutex_ held
    std::thread thread_;
};
