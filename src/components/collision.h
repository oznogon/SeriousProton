#pragma once

#include "box2d/id.h"
#include "vectorUtils.h"
#include <glm/vec2.hpp>
#include <cmath>

namespace sp
{
namespace multiplayer { class TransformReplication; class PhysicsReplication; }

class CollisionSystem;

// Transform component, to give an entity a position and rotation in the world.
class Transform
{
public:
    // World position is double-precision so large worlds do not jitter.
    // Relative/local vectors derived from it should be cast to float after
    // subtracting in double.
    glm::dvec2 getPosition() const { return position; }
    float getRotation() const { return rotation; }

    void setPosition(glm::dvec2 v)
    {
        if (v == position) return;
        position = v;
        position_user_set = true;
        multiplayer_dirty = true;
    }
    void setPosition(glm::vec2 v) { setPosition(glm::dvec2(static_cast<double>(v.x), static_cast<double>(v.y))); }

    void setRotation(float angle)
    {
        if (angle == rotation) return;
        rotation = angle;
        rotation_user_set = true;
        multiplayer_dirty = true;
    }

    // Only use the NoReplication version if the client simulates the same movement.
    void setPositionNoReplication(glm::dvec2 v)
    {
        position = v;
        position_user_set = true;
    }
    void setPositionNoReplication(glm::vec2 v) { setPositionNoReplication(glm::dvec2(static_cast<double>(v.x), static_cast<double>(v.y))); }

    // Apply an authoritative (server) transform received over the network.
    // Small corrections are blended instead of teleported, which spreads the
    // snap that the old instant-setPosition produced over several packets;
    // large corrections (initial state, teleports, respawns) still snap.
    // `now` is engine elapsed time in seconds. Only used on clients.
    void setPositionFromReplication(glm::dvec2 v, float angle, float now)
    {
        constexpr double kSnapDistance = 1000.0;
        constexpr float kSnapAngle = 45.0f;
        bool snap = !replication_initialized;
        if (!snap)
        {
            glm::dvec2 delta = v - position;
            double dist2 = delta.x * delta.x + delta.y * delta.y;
            float angle_delta = angleDifference(rotation, angle);
            if (dist2 > kSnapDistance * kSnapDistance || std::abs(angle_delta) > kSnapAngle)
                snap = true;
        }
        if (snap)
        {
            position = v;
            rotation = angle;
        }
        else
        {
            float dt = now - last_replication_time;
            if (dt < 0.0f) dt = 0.0f;
            if (dt > 1.0f) dt = 1.0f;
            // Exponential blend, ~100ms time constant, clamped so sparse
            // packets still make progress without a full snap.
            float alpha = 1.0f - std::exp(-dt * 10.0f);
            if (alpha < 0.15f) alpha = 0.15f;
            if (alpha > 0.8f) alpha = 0.8f;
            position += (v - position) * static_cast<double>(alpha);
            rotation += angleDifference(rotation, angle) * alpha;
        }
        replication_initialized = true;
        last_replication_time = now;
        replication_target_position = v;
        has_replication_target = true;
        position_user_set = true;
        rotation_user_set = true;
    }

    // Delta variant of setPositionFromReplication: advances the tracked
    // authoritative target by a relative delta (sent since the last
    // absolute keyframe), then blends toward the reconstructed absolute
    // position exactly as the absolute path does. Accumulation error is
    // bounded by periodic keyframes from the server (see
    // TransformReplication), and TCP delivery is reliable/ordered.
    void setPositionFromReplicationDelta(glm::dvec2 delta, float angle, float now)
    {
        if (!has_replication_target)
        {
            replication_target_position = position;
            has_replication_target = true;
        }
        replication_target_position += delta;
        setPositionFromReplication(replication_target_position, angle, now);
    }

    void setRotationNoReplication(float angle)
    {
        rotation = angle;
        rotation_user_set = true;
    }
private:
    bool position_user_set = false;
    bool rotation_user_set = false;
    bool multiplayer_dirty = false;

    glm::dvec2 position{};
    float rotation = 0.0f;

    bool replication_initialized = false;
    float last_replication_time = 0.0f;
    glm::dvec2 replication_target_position{};
    bool has_replication_target = false;
    // Server-side: delta updates sent since the last absolute keyframe.
    // Starts at the keyframe interval so the first send is absolute.
    uint32_t updates_since_keyframe = 512;

    float last_send_time = 0.0f;
    glm::dvec2 last_send_position{};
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