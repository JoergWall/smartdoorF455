#include "weather.hpp"

/**
 * @file weather.cpp
 * @brief Position parsing, Open-Meteo answer parsing and the download thread.
 */

#include <algorithm>
#include <cctype>
#include <cmath>
#include <iostream>
#include <memory>
#include <sstream>

#include <boost/property_tree/json_parser.hpp>
#include <boost/property_tree/ptree.hpp>
#include <curl/curl.h>

#include "config.hpp"

namespace {
constexpr auto kMaxReportAge = std::chrono::hours(3); // older weather is hidden instead of shown as current
constexpr auto kFirstRetryDelay = std::chrono::seconds(30);
constexpr long kConnectTimeoutS = 10;
constexpr long kTimeoutS = 20;
constexpr std::size_t kMaxAnswerBytes = 64 * 1024; // a normal answer has less than 1 KB

// Degrees with optional minutes and seconds.
std::optional<double> toDegrees(const std::vector<double>& parts)
{
    if (parts.empty() || parts.size() > 3) {
        return std::nullopt;
    }
    double value = std::abs(parts[0]);
    double divisor = 60.0;
    for (std::size_t i = 1; i < parts.size(); ++i, divisor *= 60.0) {
        if (parts[i] < 0.0 || parts[i] >= 60.0) {
            return std::nullopt;
        }
        value += parts[i] / divisor;
    }
    return parts[0] < 0.0 ? -value : value;
}

std::size_t appendAnswer(char* data, std::size_t size, std::size_t count, void* target)
{
    auto* answer = static_cast<std::string*>(target);
    const std::size_t bytes = size * count;
    if (answer->size() + bytes > kMaxAnswerBytes) {
        return 0; // makes curl abort the transfer
    }
    answer->append(data, bytes);
    return bytes;
}

int cancelWhenStopping(void* stopping, curl_off_t, curl_off_t, curl_off_t, curl_off_t)
{
    return static_cast<const std::atomic<bool>*>(stopping)->load() ? 1 : 0;
}
} // namespace

std::optional<GeoPoint> parseGeoPoint(const std::string& text)
{
    // Split into numbers and hemisphere letters; degree, minute and second signs only separate.
    std::vector<std::vector<double>> groups(1);
    std::string hemispheres;
    std::size_t numberCount = 0;
    bool lettersFirst = false;
    for (std::size_t i = 0; i < text.size();) {
        const unsigned char c = static_cast<unsigned char>(text[i]);
        const bool sign = (c == '-' || c == '+') && i + 1 < text.size() && std::isdigit(static_cast<unsigned char>(text[i + 1]));
        if (std::isdigit(c) || sign) {
            const std::size_t start = i++;
            while (i < text.size() && (std::isdigit(static_cast<unsigned char>(text[i])) || text[i] == '.')) {
                ++i;
            }
            std::istringstream number(text.substr(start, i - start));
            number.imbue(std::locale::classic());
            double value = 0.0;
            if (!(number >> value) || !number.eof()) {
                return std::nullopt;
            }
            groups.back().push_back(value);
            ++numberCount;
        } else if (std::isalpha(c)) {
            const char upper = static_cast<char>(std::toupper(c));
            const char letter = upper == 'O' ? 'E' : upper; // German "Ost"
            if (std::string("NSEW").find(letter) == std::string::npos || hemispheres.size() == 2) {
                return std::nullopt;
            }
            lettersFirst = lettersFirst || numberCount == 0;
            hemispheres += letter;
            if (!lettersFirst || hemispheres.size() == 2) {
                groups.emplace_back(); // the letter ends the first coordinate, or starts the second one
            }
            ++i;
        } else {
            ++i;
        }
    }

    std::vector<double> first = groups[0];
    std::vector<double> second = groups.size() > 1 ? groups[1] : std::vector<double>();
    if (groups.size() > 2 && !groups[2].empty()) {
        return std::nullopt;
    }
    if (hemispheres.empty()) {
        // Without letters the numbers belong half to the latitude and half to the longitude.
        if (numberCount != 2 && numberCount != 4 && numberCount != 6) {
            return std::nullopt;
        }
        second.assign(first.begin() + static_cast<std::ptrdiff_t>(numberCount / 2), first.end());
        first.resize(numberCount / 2);
    } else if (hemispheres.size() != 2) {
        return std::nullopt;
    }

    auto latitude = toDegrees(first);
    auto longitude = toDegrees(second);
    if (!latitude || !longitude) {
        return std::nullopt;
    }
    if (!hemispheres.empty()) {
        const auto isNorthSouth = [](char letter) { return letter == 'N' || letter == 'S'; };
        if (isNorthSouth(hemispheres[0]) == isNorthSouth(hemispheres[1]) || *latitude < 0.0 || *longitude < 0.0) {
            return std::nullopt;
        }
        if (!isNorthSouth(hemispheres[0])) {
            std::swap(latitude, longitude);
            std::swap(hemispheres[0], hemispheres[1]);
        }
        if (hemispheres[0] == 'S') {
            *latitude = -*latitude;
        }
        if (hemispheres[1] == 'W') {
            *longitude = -*longitude;
        }
    }
    if (std::abs(*latitude) > 90.0 || std::abs(*longitude) > 180.0) {
        return std::nullopt;
    }
    return GeoPoint{*latitude, *longitude};
}

std::optional<GeoPoint> readWeatherLocation(const Config& config)
{
    const auto node = config.table()["weather"]["weatherlocation"];
    if (const auto* numbers = node.as_array()) {
        const auto latitude = node[0].value<double>();
        const auto longitude = node[1].value<double>();
        if (numbers->size() != 2 || !latitude || !longitude || !(std::abs(*latitude) <= 90.0) || !(std::abs(*longitude) <= 180.0)) {
            return std::nullopt;
        }
        return GeoPoint{*latitude, *longitude};
    }
    return parseGeoPoint(node.value_or(std::string()));
}

double readWeatherPageSeconds(const Config& config)
{
    const double seconds = config.getDouble("weather.weatherpagetime", kDefaultWeatherPageSeconds);
    if (seconds >= kMinWeatherPageSeconds && seconds <= kMaxWeatherPageSeconds) { // false for NaN
        return seconds;
    }
    std::cerr << "Config warning: 'weather.weatherpagetime' must be between " << static_cast<int>(kMinWeatherPageSeconds) << " and "
              << static_cast<int>(kMaxWeatherPageSeconds) << " seconds; using " << static_cast<int>(kDefaultWeatherPageSeconds) << std::endl;
    return kDefaultWeatherPageSeconds;
}

WeatherKind weatherKindFromWmoCode(int code)
{
    switch (code) {
    case 0:
    case 1:
        return WeatherKind::Clear;
    case 2:
        return WeatherKind::PartlyCloudy;
    case 45:
    case 48:
        return WeatherKind::Fog;
    case 51:
    case 53:
    case 55:
    case 56:
    case 57:
        return WeatherKind::Drizzle;
    case 61:
    case 63:
    case 66:
    case 80:
    case 81:
        return WeatherKind::Rain;
    case 65:
    case 67:
    case 82:
        return WeatherKind::HeavyRain;
    case 71:
    case 73:
    case 75:
    case 77:
    case 85:
    case 86:
        return WeatherKind::Snow;
    case 95:
    case 96:
    case 99:
        return WeatherKind::Thunderstorm;
    default:
        return WeatherKind::Overcast; // 3 and codes that are not defined
    }
}

std::optional<WeatherReport> parseWeatherReport(const std::string& json, std::string& error)
{
    namespace pt = boost::property_tree;
    try {
        pt::ptree root;
        std::istringstream stream(json);
        pt::read_json(stream, root);
        if (root.get("error", false)) {
            error = root.get<std::string>("reason", "unknown error");
            return std::nullopt;
        }

        WeatherReport report;
        report.temperature = root.get<double>("current.temperature_2m");
        report.windSpeed = root.get<double>("current.wind_speed_10m");
        report.kind = weatherKindFromWmoCode(root.get<int>("current.weather_code"));
        report.isDay = root.get<int>("current.is_day") != 0;

        for (const auto& day : root.get_child("daily.time")) {
            DailyForecast forecast;
            forecast.date = day.second.get_value<std::string>();
            report.days.push_back(forecast);
        }
        // Every value is an array with one entry per day.
        const auto forEachDay = [&](const std::string& name, const auto& assign) {
            const auto& values = root.get_child("daily." + name);
            if (values.size() != report.days.size()) {
                throw std::runtime_error("unexpected number of days for " + name);
            }
            std::size_t index = 0;
            for (const auto& value : values) {
                assign(report.days[index++], value.second);
            }
        };
        forEachDay("weather_code", [](DailyForecast& day, const pt::ptree& value) { day.kind = weatherKindFromWmoCode(value.get_value<int>()); });
        forEachDay("temperature_2m_max", [](DailyForecast& day, const pt::ptree& value) { day.temperatureMax = value.get_value<double>(); });
        forEachDay("temperature_2m_min", [](DailyForecast& day, const pt::ptree& value) { day.temperatureMin = value.get_value<double>(); });
        forEachDay("wind_speed_10m_max", [](DailyForecast& day, const pt::ptree& value) { day.windMax = value.get_value<double>(); });
        forEachDay("precipitation_probability_max", [](DailyForecast& day, const pt::ptree& value) {
            if (const auto percent = value.get_value_optional<int>()) {
                day.precipitationProbability = *percent;
            }
        });
        return report;
    } catch (const std::exception& e) {
        error = std::string("unexpected answer: ") + e.what();
        return std::nullopt;
    }
}

std::string weatherRequestUrl(const GeoPoint& position)
{
    std::ostringstream url;
    url.imbue(std::locale::classic());
    url.setf(std::ios::fixed);
    url.precision(2);
    url << "https://api.open-meteo.com/v1/forecast?latitude=" << position.latitude << "&longitude=" << position.longitude
        << "&current=temperature_2m,weather_code,wind_speed_10m,is_day"
           "&daily=weather_code,temperature_2m_max,temperature_2m_min,wind_speed_10m_max,precipitation_probability_max"
           "&timezone=auto&forecast_days=3";
    return url.str();
}

WeatherService::WeatherService(const GeoPoint& position, std::chrono::minutes updateInterval)
    : url_(weatherRequestUrl(position)), updateInterval_(updateInterval)
{
}

WeatherService::~WeatherService()
{
    stop();
}

void WeatherService::start()
{
    if (thread_.joinable()) {
        return;
    }
    stopping_ = false;
    curl_global_init(CURL_GLOBAL_DEFAULT); // before the thread starts; further calls are only counted
    thread_ = std::thread([this]() { run(); });
}

void WeatherService::stop()
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopping_ = true;
    }
    wakeUp_.notify_all();
    if (thread_.joinable()) {
        thread_.join();
    }
}

std::optional<WeatherReport> WeatherService::latest() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (!report_ || std::chrono::steady_clock::now() - reportTime_ > kMaxReportAge) {
        return std::nullopt;
    }
    return report_;
}

void WeatherService::run()
{
    std::chrono::seconds retryDelay = kFirstRetryDelay;
    bool lastUpdateFailed = true; // logs the first successful update
    bool failureLogged = false;
    while (!stopping_) {
        std::string error;
        std::chrono::seconds delay = updateInterval_;
        // Nothing may escape the thread: std::terminate would stop the door controller.
        bool updated = false;
        try {
            updated = update(error);
        } catch (const std::exception& e) {
            error = e.what();
        }
        if (stopping_) {
            return;
        }
        if (updated) {
            if (lastUpdateFailed) {
                std::cout << "Weather: forecast received" << std::endl;
            }
            lastUpdateFailed = false;
            failureLogged = false;
            retryDelay = kFirstRetryDelay;
        } else {
            if (!failureLogged) {
                std::cerr << "Warning: weather forecast not available: " << error << "; trying again" << std::endl;
                failureLogged = true;
            }
            lastUpdateFailed = true;
            delay = std::min<std::chrono::seconds>(retryDelay, updateInterval_);
            retryDelay *= 2;
            retryDelay = std::min<std::chrono::seconds>(retryDelay, updateInterval_);
        }
        std::unique_lock<std::mutex> lock(mutex_);
        wakeUp_.wait_for(lock, delay, [this]() { return stopping_.load(); });
    }
}

bool WeatherService::update(std::string& error)
{
    const std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl(curl_easy_init(), &curl_easy_cleanup);
    if (!curl) {
        error = "curl_easy_init failed";
        return false;
    }
    std::string answer;
    char curlError[CURL_ERROR_SIZE] = "";
    curl_easy_setopt(curl.get(), CURLOPT_URL, url_.c_str());
    curl_easy_setopt(curl.get(), CURLOPT_USERAGENT, "smartdoorF455");
    curl_easy_setopt(curl.get(), CURLOPT_NOSIGNAL, 1L); // required in programs with several threads
    curl_easy_setopt(curl.get(), CURLOPT_CONNECTTIMEOUT, kConnectTimeoutS);
    curl_easy_setopt(curl.get(), CURLOPT_TIMEOUT, kTimeoutS);
    curl_easy_setopt(curl.get(), CURLOPT_ERRORBUFFER, curlError);
    curl_easy_setopt(curl.get(), CURLOPT_WRITEFUNCTION, appendAnswer);
    curl_easy_setopt(curl.get(), CURLOPT_WRITEDATA, &answer);
    curl_easy_setopt(curl.get(), CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl.get(), CURLOPT_XFERINFOFUNCTION, cancelWhenStopping);
    curl_easy_setopt(curl.get(), CURLOPT_XFERINFODATA, &stopping_);

    const CURLcode result = curl_easy_perform(curl.get());
    if (result != CURLE_OK) {
        error = curlError[0] != '\0' ? curlError : curl_easy_strerror(result);
        return false;
    }
    long status = 0;
    curl_easy_getinfo(curl.get(), CURLINFO_RESPONSE_CODE, &status);
    auto report = parseWeatherReport(answer, error); // explains errors such as a wrong position, too
    if (status != 200 || !report) {
        error = "HTTP " + std::to_string(status) + (error.empty() ? "" : ", " + error);
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    report_ = std::move(report);
    reportTime_ = std::chrono::steady_clock::now();
    return true;
}
