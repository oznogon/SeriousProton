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
    glm::vec2 getPosition() const;
    void setPosition(glm::vec2 v);
    float getRotation() const;
    float getHeading() const;
    void setRotation(float angle);
    void setHeading(float angle);
    // Use the NoReplication version only if the client simulates the same
    // movement.
    void setPositionNoReplication(glm::vec2 v);
    void setRotationNoReplication(float angle);
    // Interpolate Transforms on clients between updates.
    void addInterpolationSnapshot(glm::vec2 new_position, float new_rotation, float time);
    // Sample the interpolated Transform at the given time. Times after the
    // newest snapshot extrapolate along the last segment, bounded, so sparse
    // updates fallback instead of freezing on the newest snapshot.
    bool getInterpolatedTransform(float time, glm::vec2& out_position, float& out_rotation);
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

    Type getType() const;
    void setType(Type type);
    Shape getShape() const;
    glm::vec2 getSize() const;
    float getLargestDimension() const;
    float getSmallestDimension() const;
    void setCircle(Type type, float radius);
    void setRectangle(Type type, glm::vec2 new_size);

    glm::vec2 getVelocity() const;
    void setVelocity(glm::vec2 velocity);
    float getAngularVelocity() const;
    void setAngularVelocity(float velocity);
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