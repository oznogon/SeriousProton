#ifndef SFML_EXTRA_VECTOR_UTILS_H
#define SFML_EXTRA_VECTOR_UTILS_H

#include <math.h>
#include <cmath>

#include <glm/vec2.hpp>          //for glm::vec2
#include <glm/vec3.hpp>          //for glm::vec3
#include <glm/geometric.hpp>     //for glm::lenght and glm::dot
#include <glm/gtx/norm.hpp>      //for glm::lenght2
#include <glm/trigonometric.hpp> //for glm::radians and glm::degrees

static inline glm::vec2 vec2FromAngle(float angle)
{
    float a = glm::radians(angle);
    return glm::vec2(cosf(a), sinf(a));
}

static inline float vec2ToAngle(const glm::vec2& v)
{
    return glm::degrees(atan2(v.y, v.x));
}

static inline glm::vec2 rotateVec2(const glm::vec2& v, const float& angle)
{
    float a = glm::radians(angle);
    return glm::vec2(cosf(a), sinf(a)) * v.x + glm::vec2(-sinf(a), cosf(a)) * v.y;
}

// Double-precision world-position helpers. Absolute positions are stored as
// glm::dvec2; compute differences/rotations in double, then cast the (bounded,
// local) result back to float via toVec2() for local/render math.
static inline glm::dvec2 toDVec2(const glm::vec2& v)
{
    return glm::dvec2(static_cast<double>(v.x), static_cast<double>(v.y));
}

static inline glm::vec2 toVec2(const glm::dvec2& v)
{
    return glm::vec2(static_cast<float>(v.x), static_cast<float>(v.y));
}

static inline glm::vec3 toVec3(const glm::dvec3& v)
{
    return glm::vec3(static_cast<float>(v.x), static_cast<float>(v.y), static_cast<float>(v.z));
}

static inline glm::dvec2 rotateVec2(const glm::dvec2& v, const float& angle)
{
    const double a = glm::radians(static_cast<double>(angle));
    const double c = std::cos(a);
    const double s = std::sin(a);
    return glm::dvec2(c, s) * v.x + glm::dvec2(-s, c) * v.y;
}

static inline double vec2ToAngle(const glm::dvec2& v)
{
    return glm::degrees(std::atan2(v.y, v.x));
}

// Return the intersection of the infinite line trough points p0 and p1 and infinite line trough points p2 and p3.
static inline glm::vec2 lineLineIntersection(const glm::vec2& p0, const glm::vec2& p1, const glm::vec2& p2, const glm::vec2& p3)
{
    float A1 = p1.y - p0.y;
    float B1 = p0.x - p1.x;
    float C1 = A1*p0.x + B1*p0.y;

    float A2 = p3.y - p2.y;
    float B2 = p2.x - p3.x;
    float C2 = A2 * p2.x + B2 * p2.y;

    float det = A1*B2 - A2*B1;
    if (det == 0)
        return p0;
    return glm::vec2((B2*C1 - B1*C2)/det, (A1 * C2 - A2 * C1) / det);
}

/* Return the difference between angle_a and angle_b within a range of -180 and 180 degrees */
static inline float angleDifference(float angle_a, float angle_b)
{
    float ret = (angle_b - angle_a);
    while(ret > 180) ret -= 360;
    while(ret < -180) ret += 360;
    return ret;
}

/** math.h no longer defines M_PI in C++11. For... reasons? */
#ifndef M_PI
#define M_PI 3.14159265358979323846f
#endif

#endif//SFML_EXTRA_VECTOR_UTILS_H
