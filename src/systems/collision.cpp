#include "systems/collision.h"
#include "components/collision.h"
#include "ecs/query.h"
#include "engine.h"
#include "random.h"
#include "vectorUtils.h"
#include <unordered_set>
#include <limits>
#include <cmath>

#include <glm/trigonometric.hpp>
#include <glm/geometric.hpp>

#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wsuggest-override"
#pragma GCC diagnostic ignored "-Wdouble-promotion"
#endif//__GNUC__
#include "box2d/box2d.h"
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif//__GNUC__

#define BOX2D_SCALE 20.0f

static inline glm::vec2 b2v(b2Vec2 v)
{
    return glm::vec2(v.x * BOX2D_SCALE, v.y * BOX2D_SCALE);
}

static inline b2Vec2 v2b(glm::vec2 v)
{
    return b2Vec2{v.x / BOX2D_SCALE, v.y / BOX2D_SCALE};
}

static b2WorldId worldId = b2_nullWorldId;
static std::unordered_set<uint64_t> body_tracking;

namespace sp
{
std::vector<CollisionHandler*> CollisionSystem::handlers;

glm::vec2 Transform::getPosition() const { return position; }
float Transform::getRotation() const { return rotation; }

void Transform::setPosition(glm::vec2 v)
{
    if (v == position) return;
    position = v;
    position_user_set = true;
    multiplayer_dirty = true;
}

void Transform::setRotation(float angle)
{
    if (angle == rotation) return;
    rotation = angle;
    rotation_user_set = true;
    multiplayer_dirty = true;
}

float Transform::getHeading() const
{
    float angle = fmodf(rotation + 90.0f, 360.0f);
    if (angle < 360.0f) angle += 360.0f;
    return angle;
}

void Transform::setHeading(float heading)
{
    float angle = fmodf(heading - 90.0f, 360.0f);
    if (angle < 360.0f) angle += 360.0f;
    this->rotation = angle;
}

// Use the NoReplication version only if the client simulates the same
// movement.
void Transform::setPositionNoReplication(glm::vec2 v)
{
    position = v;
    position_user_set = true;
}

void Transform::setRotationNoReplication(float angle)
{
    rotation = angle;
    rotation_user_set = true;
}

// Interpolate Transforms on clients between updates.
void Transform::addInterpolationSnapshot(glm::vec2 new_position, float new_rotation, float time)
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
bool Transform::getInterpolatedTransform(float time, glm::vec2& out_position, float& out_rotation)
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

namespace
{
struct Collision
{
    sp::ecs::Entity A;
    sp::ecs::Entity B;
    float collision_force;
};
}

void CollisionSystem::update(float delta)
{
    if (!B2_IS_NON_NULL(worldId))
    {
        b2WorldDef worldDef = b2DefaultWorldDef();
        worldDef.gravity = b2Vec2{0, 0};
        worldDef.hitEventThreshold = 1.0f;
        worldId = b2CreateWorld(&worldDef);
    }
    if (delta <= 0.0f) return;

    for (auto [entity, transform, physics] : sp::ecs::Query<Transform, Physics>())
    {
        if (physics.physics_dirty)
        {
            physics.physics_dirty = false;
            sp::ecs::Entity* ptr;

            if (B2_IS_NON_NULL(physics.body))
            {
                ptr = (sp::ecs::Entity*)b2Body_GetUserData(physics.body);
                body_tracking.erase(b2StoreBodyId(physics.body));
                b2DestroyBody(physics.body);
            }
            else
            {
                ptr = new sp::ecs::Entity();
                *ptr = entity;
            }

            b2BodyDef bodyDef = b2DefaultBodyDef();
            bodyDef.type = physics.type == Physics::Type::Static ? b2_kinematicBody : b2_dynamicBody;
            bodyDef.userData = ptr;
            bodyDef.enableSleep = false;
            bodyDef.position = v2b(transform.position);
            bodyDef.rotation = b2MakeRot(glm::radians(transform.rotation));
            physics.body = b2CreateBody(worldId, &bodyDef);
            body_tracking.insert(b2StoreBodyId(physics.body));

            b2ShapeDef shapeDef = b2DefaultShapeDef();
            shapeDef.density = 1.0f;
            shapeDef.material.friction = 0.0f;
            shapeDef.isSensor = physics.type == Physics::Type::Sensor;
            // enableSensorEvents flag required for sensor overlap detection
            // (mostly missiles and asteroids in EE).
            shapeDef.enableSensorEvents = true;
            shapeDef.enableContactEvents = physics.type != Physics::Type::Sensor;
            shapeDef.enableHitEvents = physics.type != Physics::Type::Sensor;

            if (physics.shape == Physics::Shape::Circle)
            {
                b2Circle circle;
                circle.center = b2Vec2{0, 0};
                circle.radius = physics.size.x / BOX2D_SCALE;
                b2CreateCircleShape(physics.body, &shapeDef, &circle);
            }
            else
            {
                b2Polygon box = b2MakeBox(physics.size.x / 2.0f / BOX2D_SCALE, physics.size.y / 2.0f / BOX2D_SCALE);
                b2CreatePolygonShape(physics.body, &shapeDef, &box);
            }
        }

        if (!B2_IS_NON_NULL(physics.body)) continue;

        if (transform.position_user_set)
        {
            b2Body_SetTransform(physics.body, v2b(transform.position), b2Body_GetRotation(physics.body));
            transform.position_user_set = false;
        }

        if (transform.rotation_user_set)
        {
            b2Body_SetTransform(physics.body, b2Body_GetPosition(physics.body), b2MakeRot(glm::radians(transform.rotation)));
            transform.rotation_user_set = false;
        }

        if (physics.linear_velocity_user_set)
        {
            b2Body_SetLinearVelocity(physics.body, v2b(physics.linear_velocity));
            physics.linear_velocity_user_set = false;
        }

        if (physics.angular_velocity_user_set)
        {
            b2Body_SetAngularVelocity(physics.body, glm::radians(physics.angular_velocity));
            physics.angular_velocity_user_set = false;
        }
    }

    b2World_Step(worldId, delta, 4);

    std::vector<Collision> collision_pair_list;
    std::unordered_set<uint64_t> processed_pairs;

    // Add contact hit events to the collisions list.
    {
        b2ContactEvents events = b2World_GetContactEvents(worldId);
        for (int i = 0; i < events.hitCount; i++)
        {
            b2ContactHitEvent& hit = events.hitEvents[i];

            b2BodyId bodyA = b2Shape_GetBody(hit.shapeIdA);
            b2BodyId bodyB = b2Shape_GetBody(hit.shapeIdB);

            sp::ecs::Entity* a_ptr = (sp::ecs::Entity*)b2Body_GetUserData(bodyA);
            sp::ecs::Entity* b_ptr = (sp::ecs::Entity*)b2Body_GetUserData(bodyB);

            if (!a_ptr || !*a_ptr || !b_ptr || !*b_ptr) continue;

            uint32_t a = a_ptr->getIndex();
            uint32_t b = b_ptr->getIndex();
            if (a == b) continue;

            if (a > b) std::swap(a, b);

            uint64_t pair_key = (uint64_t(a) << 32) | uint64_t(b);

            if (processed_pairs.find(pair_key) != processed_pairs.end())
                continue;

            processed_pairs.insert(pair_key);
            LOG(Debug, "[collisionsystem] Adding hit event collision, hit.approachSpeed = ", hit.approachSpeed, ", * BOX2D_SCALE (force) = ", hit.approachSpeed * BOX2D_SCALE);
            collision_pair_list.push_back({*a_ptr, *b_ptr, hit.approachSpeed * BOX2D_SCALE});
        }
    }

    auto now = engine->getElapsedTime();
    std::unordered_set<uint64_t> active_bodies;
    for (auto [entity, transform, physics] : sp::ecs::Query<Transform, Physics>())
    {
        if (!B2_IS_NON_NULL(physics.body))
        {
            physics.physics_dirty = true;
            continue;
        }

        active_bodies.insert(b2StoreBodyId(physics.body));

        transform.position = b2v(b2Body_GetPosition(physics.body));
        transform.rotation = glm::degrees(b2Rot_GetAngle(b2Body_GetRotation(physics.body)));
        physics.linear_velocity = b2v(b2Body_GetLinearVelocity(physics.body));
        physics.angular_velocity = glm::degrees(b2Body_GetAngularVelocity(physics.body));

        auto position_delta = glm::length(transform.position - transform.last_send_position);
        auto rotation_delta = std::abs(transform.rotation - transform.last_send_rotation);
        if (position_delta < 0.5f && rotation_delta < 0.5f) continue;

        // Mark dirty at the network tick rate once an entity has moved,
        // matching TransformReplication.
        if (transform.last_send_time + 0.05f /* 20 Hz */ < now)
            transform.multiplayer_dirty = true;
    }

    for (auto it = body_tracking.begin(); it != body_tracking.end();)
    {
        if (active_bodies.find(*it) == active_bodies.end())
        {
            b2BodyId orphan = b2LoadBodyId(*it);
            sp::ecs::Entity* ptr = (sp::ecs::Entity*)b2Body_GetUserData(orphan);
            delete ptr;
            b2DestroyBody(orphan);
            it = body_tracking.erase(it);
        }
        else ++it;
    }

    for (auto [entity, transform, physics] : sp::ecs::Query<Transform, Physics>())
    {
        if (!B2_IS_NON_NULL(physics.body)) continue;

        // Add sensor physics overlaps/collisions to the collisions list.
        if (physics.type == Physics::Type::Sensor)
        {
            b2ShapeId shapes[8];
            int shape_count = b2Body_GetShapes(physics.body, shapes, 8);
            b2ShapeId overlaps[16];
            for (int s = 0; s < shape_count && s < 8; s++)
            {
                int overlap_cap = b2Shape_GetSensorCapacity(shapes[s]);
                int overlap_count = b2Shape_GetSensorData(shapes[s], overlaps, overlap_cap < 16 ? overlap_cap : 16);
                for (int o = 0; o < overlap_count && o < 16; o++)
                {
                    if (!b2Shape_IsValid(overlaps[o])) continue;

                    b2BodyId otherBody = b2Shape_GetBody(overlaps[o]);
                    sp::ecs::Entity* other_ptr = (sp::ecs::Entity*)b2Body_GetUserData(otherBody);
                    if (!other_ptr || !*other_ptr) continue;

                    uint32_t a = entity.getIndex();
                    uint32_t b = other_ptr->getIndex();
                    if (a == b) continue;

                    if (a > b) std::swap(a, b);

                    uint64_t pair_key = (uint64_t(a) << 32) | uint64_t(b);
                    if (processed_pairs.find(pair_key) != processed_pairs.end())
                        continue;

                    processed_pairs.insert(pair_key);
                    collision_pair_list.push_back({entity, *other_ptr, 0.0f});
                }
            }
        }
        // Add contact data collisions to the collisions list.
        else
        {
            b2ContactData contacts[16];
            int count = b2Body_GetContactData(physics.body, contacts, 16);
            if (count > 16) count = 16;

            for (int i = 0; i < count; i++)
            {
                b2BodyId bodyA = b2Shape_GetBody(contacts[i].shapeIdA);
                b2BodyId bodyB = b2Shape_GetBody(contacts[i].shapeIdB);

                bool this_is_a = B2_ID_EQUALS(physics.body, bodyA);
                b2BodyId otherBody = this_is_a ? bodyB : bodyA;

                sp::ecs::Entity* other_ptr = (sp::ecs::Entity*)b2Body_GetUserData(otherBody);
                if (!other_ptr || !*other_ptr) continue;

                uint32_t a = entity.getIndex();
                uint32_t b = other_ptr->getIndex();
                if (a == b) continue;

                if (a > b) std::swap(a, b);

                uint64_t pair_key = (uint64_t(a) << 32) | uint64_t(b);
                if (processed_pairs.find(pair_key) != processed_pairs.end())
                    continue;

                processed_pairs.insert(pair_key);

                // Contact data only reports that two shapes are touching; hit events
                // provide the collision impact force. This path exists for sustained
                // contact needs (e.g. docking) where force is not used.
                float force = 0.0f;

                collision_pair_list.push_back({entity, *other_ptr, force});
            }
        }
    }

    for (auto& pair : collision_pair_list)
    {
        if (!pair.A || !pair.B) continue;

        for (auto handler : handlers)
        {
            if (!pair.A || !pair.B) break;
            handler->collision(pair.A, pair.B, pair.collision_force);

            if (!pair.A || !pair.B) break;
            handler->collision(pair.B, pair.A, pair.collision_force);
        }
    }
}

static bool queryCallback(b2ShapeId shapeId, void* context)
{
    auto list = (std::vector<sp::ecs::Entity>*)context;
    b2BodyId bodyId = b2Shape_GetBody(shapeId);
    auto ptr = (sp::ecs::Entity*)b2Body_GetUserData(bodyId);
    if (ptr && *ptr) list->push_back(*ptr);
    return true;
}

std::vector<sp::ecs::Entity> CollisionSystem::queryArea(glm::vec2 lowerBound, glm::vec2 upperBound)
{
    std::vector<sp::ecs::Entity> list;
    b2AABB aabb;
    aabb.lowerBound = v2b(lowerBound);
    aabb.upperBound = v2b(upperBound);
    if (aabb.lowerBound.x > aabb.upperBound.x)
        std::swap(aabb.upperBound.x, aabb.lowerBound.x);
    if (aabb.lowerBound.y > aabb.upperBound.y)
        std::swap(aabb.upperBound.y, aabb.lowerBound.y);
    if (B2_IS_NON_NULL(worldId))
        b2World_OverlapAABB(worldId, b2Pos_zero, aabb, b2DefaultQueryFilter(), queryCallback, &list);

    return list;
}

RayCastResult CollisionSystem::rayCast(glm::vec2 origin, glm::vec2 direction, float max_distance,
                                       const std::function<bool(sp::ecs::Entity)>& filter)
{
    RayCastResult result;

    const float direction_length = glm::length(direction);
    if (direction_length <= 0.0001f || max_distance <= 0.0f)
        return result;

    direction /= direction_length;

    float best_fraction = max_distance;

    for (auto [entity, transform, physics] : sp::ecs::Query<Transform, Physics>())
    {
        if (!entity) continue;
        if (filter && !filter(entity)) continue;

        const glm::vec2 local_origin = rotateVec2(origin - transform.getPosition(), -transform.getRotation());
        const glm::vec2 local_direction = rotateVec2(direction, -transform.getRotation());

        float hit_fraction = -1.0f;
        glm::vec2 local_normal{};

        if (physics.shape == Physics::Shape::Circle)
        {
            const float radius = physics.size.x;
            const float c = glm::dot(local_origin, local_origin) - radius * radius;

            if (c <= 0.0f)
            {
                hit_fraction = 0.0f;
                local_normal = -local_direction;
            }
            else
            {
                const float b = glm::dot(local_origin, local_direction);
                const float discriminant = b * b - c;
                if (discriminant < 0.0f) continue;

                const float root = std::sqrt(discriminant);
                hit_fraction = -b - root;
                if (hit_fraction < 0.0f) hit_fraction = -b + root;
                if (hit_fraction < 0.0f) continue;

                local_normal = glm::normalize(local_origin + local_direction * hit_fraction);
            }
        }
        else
        {
            const glm::vec2 half_size = physics.size * 0.5f;
            float enter = -std::numeric_limits<float>::infinity();
            float exit = std::numeric_limits<float>::infinity();
            glm::vec2 enter_normal{};
            bool miss = false;

            for (int axis = 0; axis < 2; axis++)
            {
                if (std::abs(local_direction[axis]) <= 0.00001f)
                {
                    if (local_origin[axis] < -half_size[axis] || local_origin[axis] > half_size[axis])
                    {
                        miss = true;
                        break;
                    }
                    continue;
                }

                float near = 0.0f;
                float far = 0.0f;
                glm::vec2 normal{};
                if (local_direction[axis] > 0.0f)
                {
                    near = (-half_size[axis] - local_origin[axis]) / local_direction[axis];
                    far = (half_size[axis] - local_origin[axis]) / local_direction[axis];
                    normal[axis] = -1.0f;
                }
                else
                {
                    near = (half_size[axis] - local_origin[axis]) / local_direction[axis];
                    far = (-half_size[axis] - local_origin[axis]) / local_direction[axis];
                    normal[axis] = 1.0f;
                }

                if (near > enter)
                {
                    enter = near;
                    enter_normal = normal;
                }
                exit = std::min(exit, far);
            }

            if (miss || enter > exit || exit < 0.0f) continue;

            if (enter < 0.0f)
            {
                hit_fraction = 0.0f;
                local_normal = -local_direction;
            }
            else
            {
                hit_fraction = enter;
                local_normal = enter_normal;
            }
        }

        if (hit_fraction < 0.0f || hit_fraction > best_fraction) continue;

        best_fraction = hit_fraction;
        result.entity = entity;
        result.fraction = hit_fraction;
        result.point = origin + direction * hit_fraction;
        result.normal = rotateVec2(local_normal, transform.getRotation());
    }

    return result;
}

std::vector<sp::ecs::Entity> TransformQuery::queryArea(glm::vec2 lowerBound, glm::vec2 upperBound)
{
    std::vector<sp::ecs::Entity> result;

    for (auto [entity, transform, physics] : sp::ecs::Query<Transform, sp::ecs::optional<Physics>>())
    {
        auto radius = physics ? physics->getSize().x : 0;

        if (transform.getPosition().x + radius < lowerBound.x || transform.getPosition().x - radius > upperBound.x)
            continue;
        if (transform.getPosition().y + radius < lowerBound.y || transform.getPosition().y - radius > upperBound.y)
            continue;

        result.push_back(entity);
    }

    return result;
}

Physics::Type Physics::getType() const { return type; }

void Physics::setType(Type type)
{
    if (type == this->type) return;

    this->type = type;
    physics_dirty = true;
    multiplayer_dirty = true;
}

void Physics::setCircle(Type type, float radius)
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

void Physics::setRectangle(Type type, glm::vec2 new_size)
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

Physics::Shape Physics::getShape() const { return shape; }
glm::vec2 Physics::getSize() const { return size; }
float Physics::getLargestDimension() const { return std::max(size.x, size.y); }
float Physics::getSmallestDimension() const { return std::min(size.x, size.y); }

glm::vec2 Physics::getVelocity() const { return linear_velocity; }
float Physics::getAngularVelocity() const { return angular_velocity; }
void Physics::setVelocity(glm::vec2 velocity)
{
    linear_velocity_user_set = true;
    linear_velocity = velocity;
}

void Physics::setAngularVelocity(float velocity)
{
    angular_velocity_user_set = true;
    angular_velocity = velocity;
}
}
