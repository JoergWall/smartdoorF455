#pragma once

/**
 * @file solar.hpp
 * @brief Offline sunrise/sunset decision based on the NOAA solar position algorithm.
 */

#include <ctime>

/**
 * @brief Solar elevation angle (degrees above the horizon) at a UTC instant.
 * @param latDeg Latitude in degrees, north positive.
 * @param lonDeg Longitude in degrees, east positive.
 * @param utcSeconds Seconds since the Unix epoch (UTC).
 */
double solarElevationDeg(double latDeg, double lonDeg, std::time_t utcSeconds);

/**
 * @brief True when the sun is above the standard sunrise/sunset horizon (-0.833 degrees,
 *        accounting for atmospheric refraction and the solar disc radius) at the given UTC instant.
 */
bool isDaytimeAt(double latDeg, double lonDeg, std::time_t utcSeconds);

/**
 * @brief isDaytimeAt() evaluated at the current UTC time (std::time + gmtime_r).
 */
bool isDaytimeNow(double latDeg, double lonDeg);

/** @brief Standard sunrise/sunset elevation threshold in degrees. */
constexpr double kSunriseElevationDeg = -0.833;
