#include "weather.hpp"

/**
 * @file weather.cpp
 * @brief Parsing of the options and of the answers of both weather services, and the download thread.
 */

#include <algorithm>
#include <cctype>
#include <cmath>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <memory>
#include <sstream>

#include <boost/property_tree/json_parser.hpp>
#include <boost/property_tree/ptree.hpp>
#include <curl/curl.h>

#include "config.hpp"

namespace pt = boost::property_tree;

namespace {
constexpr auto kMaxReportAge = std::chrono::hours(3); // older weather is hidden instead of shown as current
constexpr auto kFirstRetryDelay = std::chrono::seconds(30);
constexpr long kConnectTimeoutS = 10;
constexpr long kTimeoutS = 20;
constexpr std::size_t kMaxAnswerBytes = 64 * 1024; // Open-Meteo sends less than 1 KB, the DWD about 10 KB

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

// The DWD sends whole numbers in tenths of the unit, and null or 32767 for a missing value.
std::optional<double> dwdNumber(const pt::ptree& parent, const std::string& name, double scale = 0.1)
{
    const auto value = parent.get_optional<double>(name);
    if (!value || !(std::abs(*value) < 32767.0)) {
        return std::nullopt;
    }
    return *value * scale;
}

// One hour of a DWD forecast, as {"temperature": .., "icon": .., ..}. Series that are shorter than
// "icon" leave out the first hours.
pt::ptree dwdHour(const pt::ptree& forecast, long hour)
{
    const long hours = static_cast<long>(forecast.get_child("icon").size());
    pt::ptree values;
    for (const char* name : {"temperature", "precipitationTotal", "icon", "icon1h", "isDay"}) {
        const auto series = forecast.get_child_optional(name);
        const long count = series ? static_cast<long>(series->size()) : 0;
        const long index = hour - std::max(0L, hours - count);
        if (index >= 0 && index < count) {
            values.add_child(name, std::next(series->begin(), index)->second);
        }
    }
    return values;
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

// The API description does not explain the numbers. These are the meanings known from the app;
// they were compared with the forecasts of Open-Meteo for 150 stations.
WeatherKind weatherKindFromDwdIcon(int icon)
{
    switch (icon) {
    case 1: // sun
        return WeatherKind::Clear;
    case 2: // sun, some clouds
    case 3: // sun, cloudy
        return WeatherKind::PartlyCloudy;
    case 5: // fog
    case 6: // fog, slippery
        return WeatherKind::Fog;
    case 7:  // light rain
    case 8:  // rain
    case 10: // light rain, slippery
    case 12: // rain, some snow
    case 18: // sun, light rain
    case 20: // sun, rain, some snow
        return WeatherKind::Rain;
    case 9:  // heavy rain
    case 11: // heavy rain, slippery
    case 17: // hail
    case 19: // sun, heavy rain
    case 24: // sun, hail
    case 25: // sun, heavy hail
        return WeatherKind::HeavyRain;
    case 13: // rain, more snow
    case 14: // light snow
    case 15: // snow
    case 16: // heavy snow
    case 21: // sun, rain, more snow
    case 22: // sun, some snow
    case 23: // sun, more snow
        return WeatherKind::Snow;
    case 26: // thunderstorm
    case 27: // thunderstorm, rain
    case 28: // thunderstorm, heavy rain
    case 29: // thunderstorm, hail
    case 30: // thunderstorm, heavy hail
        return WeatherKind::Thunderstorm;
    default:
        return WeatherKind::Overcast; // 4 (clouds), 31 (wind) and unknown numbers
    }
}

std::optional<WeatherReport> parseWeatherReport(const std::string& json, std::string& error)
{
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

std::optional<WeatherReport> parseDwdReport(const std::string& json, const std::string& station, std::time_t now, std::string& error)
{
    try {
        pt::ptree root;
        std::istringstream stream(json);
        pt::read_json(stream, root);
        const auto overview = root.get_child_optional(station);
        if (!overview) {
            error = "the DWD has no forecast for station '" + station + "'";
            return std::nullopt;
        }

        // The closest hour, or the next one at stations that leave out the past hours.
        const pt::ptree& forecast = overview->get_child("forecast1");
        const double start = forecast.get<double>("start") / 1000.0; // given in milliseconds
        const long closest = std::lround(std::clamp((static_cast<double>(now) - start) / 3600.0, -1.0, 1000.0));
        pt::ptree hour = dwdHour(forecast, closest);
        if (!dwdNumber(hour, "temperature")) {
            hour = dwdHour(forecast, closest + 1);
        }
        const auto temperature = dwdNumber(hour, "temperature");
        if (!temperature) {
            error = "the DWD has no temperature for this hour";
            return std::nullopt;
        }

        WeatherReport report;
        report.temperature = *temperature;
        report.precipitation = dwdNumber(hour, "precipitationTotal");
        report.isDay = hour.get("isDay", true);
        const auto hourlyIcon = dwdNumber(hour, "icon1h", 1.0);
        const auto icon = hourlyIcon ? hourlyIcon : dwdNumber(hour, "icon", 1.0);
        report.kind = weatherKindFromDwdIcon(static_cast<int>(icon.value_or(0.0)));

        for (const auto& [key, day] : overview->get_child("days")) {
            const auto dayIcon = dwdNumber(day, "icon", 1.0);
            const auto high = dwdNumber(day, "temperatureMax");
            const auto low = dwdNumber(day, "temperatureMin");
            if (dayIcon && high && low) {
                report.days.push_back({day.get<std::string>("dayDate"), weatherKindFromDwdIcon(static_cast<int>(*dayIcon)), *high, *low,
                                       dwdNumber(day, "windSpeed"), std::nullopt, dwdNumber(day, "precipitation")});
            }
        }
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

std::optional<WeatherSource> readWeatherSource(const Config& config, std::string& error)
{
    const std::string service = config.getString("weather.weatherservice", "open-meteo");
    if (service == "open-meteo") {
        const auto location = readWeatherLocation(config);
        if (!location) {
            error = "'weather.weatherlocation' is missing or invalid, e.g. \"50.11, 8.68\"";
            return std::nullopt;
        }
        std::ostringstream description;
        description << std::fixed << std::setprecision(2) << "open-meteo.com for latitude " << location->latitude << ", longitude "
                    << location->longitude;
        return WeatherSource{description.str(), weatherRequestUrl(*location), parseWeatherReport};
    }
    if (service == "dwd") {
        const auto node = config.table()["weather"]["weatherstation"];
        const auto number = node.value_exact<std::int64_t>(); // 10637 without quotes
        const std::string station = number ? std::to_string(*number) : node.value_or(std::string());
        const bool valid = !station.empty() && station.size() <= 10 &&
                           std::all_of(station.begin(), station.end(), [](unsigned char c) { return std::isdigit(c) || (c >= 'A' && c <= 'Z'); });
        if (!valid) {
            error = "'weather.weatherstation' is missing or invalid, e.g. \"10637\" or \"G005\"";
            return std::nullopt;
        }
        return WeatherSource{"the DWD for station " + station,
                             "https://app-prod-ws.warnwetter.de/v30/stationOverviewExtended?stationIds=" + station,
                             [station](const std::string& answer, std::string& reason) {
                                 return parseDwdReport(answer, station, std::time(nullptr), reason);
                             }};
    }
    error = "'weather.weatherservice' must be \"open-meteo\" or \"dwd\"";
    return std::nullopt;
}

WeatherService::WeatherService(WeatherSource source, std::chrono::minutes updateInterval)
    : source_(std::move(source)), updateInterval_(updateInterval)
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
    curl_easy_setopt(curl.get(), CURLOPT_URL, source_.url.c_str());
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
    auto report = source_.parse(answer, error); // explains errors such as a wrong position, too
    if (status != 200 || !report) {
        error = "HTTP " + std::to_string(status) + (error.empty() ? "" : ", " + error);
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    report_ = std::move(report);
    reportTime_ = std::chrono::steady_clock::now();
    return true;
}
