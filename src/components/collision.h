#pragma once

#include "box2d/id.h"
#include <glm/vec2.hpp>
#include <glm/geometric.hpp>

#include <algorithm>
#include <cmath>
#include <deque>

namespace sp
{
namespace multiplayer { class TransformReplication; class PhysicsReplication; }

class CollisionSystem;

// Transform component, to give an entity a position and rotation in the world.
class Transform
{
public:
    glm::vec2 getPosition() const { return position; }
    float getRotation() const { return rotation; }

    void setPosition(glm::vec2 v)
    {
        if (v == position) return;
        position = v;
        position_user_set = true;
        multiplayer_dirty = true;
    }

    void setRotation(float angle)
    {
        if (angle == rotation) return;
        rotation = angle;
        rotation_user_set = true;
        multiplayer_dirty = true;
    }

    // Use the NoReplication version only if the client simulates the same
    // movement.
    void setPositionNoReplication(glm::vec2 v)
    {
        position = v;
        position_user_set = true;
    }

    void setRotationNoReplication(float angle)
    {
        rotation = angle;
        rotation_user_set = true;
    }

    // Interpolate Transforms on clients between updates.
    void addInterpolationSnapshot(glm::vec2 new_position, float new_rotation, float time)
    {
        if (!interpolation_buffer.empty())
        {
            auto& last = interpolation_buffer.back();
            // Teleports (jump, warp, internal dock/undock, respawn), long
            // network stalls, and out-of-order timestamps invalidate history.
            if (glm::length(new_position - last.position) > 1000.0f
                || time - last.time > 1.0f
                || time < last.time
            )
                interpolation_buffer.clear();
        }

        interpolation_buffer.push_back({time, new_position, new_rotation});

        while (interpolation_buffer.size() > 32)
            interpolation_buffer.pop_front();
    }

    // Sample the interpolated Transform at the given time. Times after the
    // newest snapshot extrapolate along the last segment, bounded, so sparse
    // updates fallback instead of freezing on the newest snapshot.
    bool getInterpolatedTransform(float time, glm::vec2& out_position, float& out_rotation)
    {
        if (interpolation_buffer.empty()) return false;

        auto rotationDeltaBetween = [](float from, float to)
        {
            float delta = std::fmod(to - from + 180.0f, 360.0f);
            if (delta < 0.0f) delta += 360.0f;
            return delta - 180.0f;
        };

        if (time <= interpolation_buffer.front().time)
        {
            out_position = interpolation_buffer.front().position;
            out_rotation = interpolation_buffer.front().rotation;
            return true;
        }

        if (time >= interpolation_buffer.back().time)
        {
            auto& last = interpolation_buffer.back();

            if (interpolation_buffer.size() < 2)
            {
                out_position = last.position;
                out_rotation = last.rotation;
                return true;
            }

            auto& prev = interpolation_buffer[interpolation_buffer.size() - 2];
            const float span = last.time - prev.time;
            const float ahead = std::min(time - last.time, 0.25f);
            const float factor = span > 0.0f ? ahead / span : 0.0f;
            out_position = last.position + (last.position - prev.position) * factor;
            out_rotation = last.rotation + rotationDeltaBetween(prev.rotation, last.rotation) * factor;

            // Keep only the last two snapshots for extrapolation.
            while (interpolation_buffer.size() > 2)
                interpolation_buffer.pop_front();

            return true;
        }

        // Prune snapshots that interpolation won't reach again, then lerp the
        // bracketing pair.
        while (interpolation_buffer.size() > 1 && interpolation_buffer[1].time <= time)
            interpolation_buffer.pop_front();

        auto& first = interpolation_buffer.front();
        auto& second = interpolation_buffer[1];
        const float span = second.time - first.time;
        const float factor = span > 0.0f ? (time - first.time) / span : 0.0f;
        out_position = first.position + (second.position - first.position) * factor;
        out_rotation = first.rotation + rotationDeltaBetween(first.rotation, second.rotation) * factor;

        return true;
    }
private:
    // Buffer an entity's state for future interpolation.
    struct InterpolationSnapshot
    {
        float time;
        glm::vec2 position;
        float rotation;
    };
    std::deque<InterpolationSnapshot> interpolation_buffer;
    bool position_user_set = false;
    bool rotation_user_set = false;
    bool multiplayer_dirty = false;

    glm::vec2 position{};
    float rotation = 0.0f;

    float last_send_time = 0.0f;
    glm::vec2 last_send_position{};
    float last_send_rotation = 0.0f;

    friend class sp::CollisionSystem;
    friend class sp::multiplayer::TransformReplication;
};

// The physics component gives the entity a physical presence in the physics
// simulation. This includes collision feedback. A physics component does
// nothing on its own, it also needs a Transform component, which is updated by
// the physics system on each physics step. Updating the Transform component
// from another location forces the Physics component to move the object to that
// position.
class Physics
{
public:
    enum class Type
    {
        Sensor,
        Dynamic,
        Static,
    };

    enum class Shape
    {
        Circle,
        Rectangle,
    };

    Type getType() const { return type; }

    void setType(Type type)
    {
        if (type == this->type) return;

        this->type = type;
        physics_dirty = true;
        multiplayer_dirty = true;
    }

    void setCircle(Type type, float radius)
    {
        if (type == this->type
            && shape == Shape::Circle
            && size.x == radius
        ) return;

        this->type = type;
        shape = Shape::Circle;
        size.x = radius;
        size.y = radius;
        physics_dirty = true;
        multiplayer_dirty = true;
    }

    void setRectangle(Type type, glm::vec2 new_size)
    {
        if (type == this->type
            && shape == Shape::Rectangle
            && size == new_size
        ) return;
        
        this->type = type;
        shape = Shape::Rectangle;
        size = new_size;
        physics_dirty = true;
        multiplayer_dirty = true;
    }

    Shape getShape() const { return shape; }
    glm::vec2 getSize() const { return size; }
    float getLargestDimension() const { return std::max(size.x, size.y); }
    float getSmallestDimension() const { return std::min(size.x, size.y); }

    glm::vec2 getVelocity() const { return linear_velocity; }
    float getAngularVelocity() const { return angular_velocity; }
    void setVelocity(glm::vec2 velocity)
    {
        linear_velocity_user_set = true;
        linear_velocity = velocity;
    }
    
    void setAngularVelocity(float velocity)
    {
        angular_velocity_user_set = true;
        angular_velocity = velocity;
    }
private:
    bool physics_dirty = true;
    bool multiplayer_dirty = false;

    Type type = Type::Sensor;
    Shape shape = Shape::Circle;
    glm::vec2 size{1.0f, 1.0f};

    b2BodyId body = b2_nullBodyId;
    glm::vec2 linear_velocity{};
    float angular_velocity = 0.0f;
    bool linear_velocity_user_set = false;
    bool angular_velocity_user_set = false;

    friend class sp::CollisionSystem;
    friend class sp::multiplayer::PhysicsReplication;
};
}