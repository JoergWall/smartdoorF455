#include "solar.hpp"

/**
 * @file solar.cpp
 * @brief NOAA solar position (declination, equation of time, hour angle) in pure C++ <cmath>.
 */

#include <algorithm>
#include <cmath>

namespace {

constexpr double kPi = 3.14159265358979323846;

double deg2rad(double d) { return d * kPi / 180.0; }
double rad2deg(double r) { return r * 180.0 / kPi; }

// Julian day (including fraction) for a Gregorian UTC calendar date and fractional hour.
double julianDay(int year, int month, int day, double hourUtc)
{
    if (month <= 2) {
        year -= 1;
        month += 12;
    }
    const int a = year / 100;
    const int b = 2 - a + a / 4;
    const double jdn = std::floor(365.25 * (year + 4716)) + std::floor(30.6001 * (month + 1)) + day + b - 1524.5;
    return jdn + hourUtc / 24.0;
}

} // namespace

double solarElevationDeg(double latDeg, double lonDeg, std::time_t utcSeconds)
{
    std::tm utc{};
    gmtime_r(&utcSeconds, &utc);

    const double hourUtc = utc.tm_hour + utc.tm_min / 60.0 + utc.tm_sec / 3600.0;
    const double jd = julianDay(utc.tm_year + 1900, utc.tm_mon + 1, utc.tm_mday, hourUtc);
    const double t = (jd - 2451545.0) / 36525.0; // Julian centuries since J2000.0

    // Geometric mean longitude and anomaly of the sun.
    double geomMeanLong = std::fmod(280.46646 + t * (36000.76983 + t * 0.0003032), 360.0);
    if (geomMeanLong < 0.0) {
        geomMeanLong += 360.0;
    }
    const double geomMeanAnom = 357.52911 + t * (35999.05029 - 0.0001537 * t);
    const double eccent = 0.016708634 - t * (0.000042037 + 0.0000001267 * t);

    // Equation of center and apparent longitude.
    const double m = deg2rad(geomMeanAnom);
    const double eqOfCenter = std::sin(m) * (1.914602 - t * (0.004817 + 0.000014 * t))
        + std::sin(2.0 * m) * (0.019993 - 0.000101 * t)
        + std::sin(3.0 * m) * 0.000289;
    const double trueLong = geomMeanLong + eqOfCenter;
    const double omega = 125.04 - 1934.136 * t;
    const double appLong = trueLong - 0.00569 - 0.00478 * std::sin(deg2rad(omega));

    // Obliquity of the ecliptic and solar declination.
    const double meanObliq = 23.0 + (26.0 + (21.448 - t * (46.815 + t * (0.00059 - t * 0.001813))) / 60.0) / 60.0;
    const double obliqCorr = meanObliq + 0.00256 * std::cos(deg2rad(omega));
    const double decl = std::asin(std::sin(deg2rad(obliqCorr)) * std::sin(deg2rad(appLong)));

    // Equation of time (minutes).
    const double y = std::tan(deg2rad(obliqCorr / 2.0)) * std::tan(deg2rad(obliqCorr / 2.0));
    const double l0 = deg2rad(geomMeanLong);
    const double eqTime = 4.0 * rad2deg(y * std::sin(2.0 * l0)
        - 2.0 * eccent * std::sin(m)
        + 4.0 * eccent * y * std::sin(m) * std::cos(2.0 * l0)
        - 0.5 * y * y * std::sin(4.0 * l0)
        - 1.25 * eccent * eccent * std::sin(2.0 * m));

    // True solar time (minutes) and hour angle.
    double trueSolarTime = std::fmod(hourUtc * 60.0 + eqTime + 4.0 * lonDeg, 1440.0);
    if (trueSolarTime < 0.0) {
        trueSolarTime += 1440.0;
    }
    double hourAngle = trueSolarTime / 4.0 - 180.0;
    if (hourAngle < -180.0) {
        hourAngle += 360.0;
    }

    const double lat = deg2rad(latDeg);
    const double ha = deg2rad(hourAngle);
    double cosZenith = std::sin(lat) * std::sin(decl) + std::cos(lat) * std::cos(decl) * std::cos(ha);
    cosZenith = std::max(-1.0, std::min(1.0, cosZenith));
    const double zenith = rad2deg(std::acos(cosZenith));
    return 90.0 - zenith;
}

bool isDaytimeAt(double latDeg, double lonDeg, std::time_t utcSeconds)
{
    return solarElevationDeg(latDeg, lonDeg, utcSeconds) > kSunriseElevationDeg;
}

bool isDaytimeNow(double latDeg, double lonDeg)
{
    return isDaytimeAt(latDeg, lonDeg, std::time(nullptr));
}
