#include "systems/collision.h"
#include "components/collision.h"
#include "ecs/query.h"
#include "engine.h"
#include "random.h"
#include "vectorUtils.h"
#include <unordered_set>
#include <limits>
#include <cmath>
#include <algorithm>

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

// World positions are double-precision in large-world mode.
static inline b2Pos v2bPos(glm::dvec2 v)
{
    return b2Pos{v.x / static_cast<double>(BOX2D_SCALE), v.y / static_cast<double>(BOX2D_SCALE)};
}

static inline glm::dvec2 b2v(b2Pos v)
{
    return glm::dvec2(v.x * static_cast<double>(BOX2D_SCALE), v.y * static_cast<double>(BOX2D_SCALE));
}

static b2WorldId worldId = b2_nullWorldId;
static std::unordered_set<uint64_t> body_tracking;

namespace sp
{
std::vector<CollisionHandler*> CollisionSystem::handlers;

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
        // Large-world support requires the double-precision build; the
        // b2CreateWorldDoublePrecision rename catches link-time mismatches,
        // this catches a misconfigured build at startup.
        if (!b2IsDoublePrecision())
            LOG(Error, "[collisionsystem] Box2D built without BOX2D_DOUBLE_PRECISION, large-world positions will jitter");
        b2WorldDef worldDef = b2DefaultWorldDef();
        worldDef.gravity = b2Vec2{0, 0};
        worldDef.hitEventThreshold = 1.0f;
        // Raise Box2D's default 400 Box2D-units/s velocity clamp: with
        // BOX2D_SCALE=20 that capped EE ships at 8,000 units/s (480k/min)
        // regardless of warp settings. 2,000 Box2D-units/s = 40,000 EE
        // units/s (2.4M/min) makes warp 10,000/level at warp 4 reachable
        // at 100% effectiveness. Trade-off: faster bodies move further
        // per substep (~8 Box2D metres at 60 Hz with 4 substeps), so
        // tunneling risk rises versus the stock cap; shipped template
        // warp speeds stay far below this.
        worldDef.maximumLinearSpeed = 2000.0f;
        worldId = b2CreateWorld(&worldDef);
    }
    if (delta <= 0.0f) return;

    float max_speed = 0.0f; // EE units/sec, for adaptive substepping below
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
            // Continuous collision (CCD) for dynamic bodies: without the
            // bullet flag, fast-body TOI only checks the static tree, and
            // EE has no static bodies (Static maps to kinematic), so fast
            // ships could tunnel through planets/stations/other bodies
            // entirely. Bullets additionally sweep against kinematic and
            // dynamic bodies. Known Box2D limitation: bullet-vs-bullet
            // pairs are skipped, so two fast ships can still tunnel
            // through each other; discrete overlap usually still catches
            // ship-sized radii at shipped speeds. Sensor bodies (missiles,
            // asteroids) intentionally stay non-bullet: their shapes are
            // sensors, which continuous collision does not stop at.
            // The lower safety factor makes the solver engage CCD at
            // moderate warp speeds instead of only extreme ones.
            bodyDef.isBullet = physics.type == Physics::Type::Dynamic;
            if (bodyDef.isBullet)
                bodyDef.safetyFactor = 0.1f;
            bodyDef.userData = ptr;
            bodyDef.enableSleep = false;
            bodyDef.position = v2bPos(transform.position);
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
            b2Body_SetTransform(physics.body, v2bPos(transform.position), b2Body_GetRotation(physics.body));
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

        max_speed = std::max(max_speed, glm::length(physics.linear_velocity));
    }

    // Adaptive substepping: bullet CCD stops a fast body's initial
    // approach, but gameplay systems re-apply velocity into a contact
    // every tick, and Box2D ignores TOI at initial overlap, so a body
    // moving many metres per substep can creep through a small body
    // over successive ticks. Bound per-substep motion to ~1 Box2D unit
    // for the fastest body (min 4 substeps as before, cap 32). At
    // shipped template speeds the fastest body moves <2 units per
    // step, so the count stays at the minimum and cost is unchanged;
    // extreme warp (40,000 EE units/s) raises it to the cap.
    int substeps = 4;
    float max_motion = delta * max_speed / BOX2D_SCALE;
    if (max_motion > 2.0f)
        substeps = std::min(32, std::max(4, static_cast<int>(std::ceil(max_motion))));

    b2World_Step(worldId, delta, substeps);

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
        if (position_delta < 0.5 && rotation_delta < 0.5f) continue;

        auto time_between_updates = 1.0f - static_cast<float>(position_delta) / 200.0f - rotation_delta / 100.0f;
        if (time_between_updates < 0.05f) time_between_updates = 0.05f;

        if (transform.last_send_time + time_between_updates < now)
            transform.multiplayer_dirty = true;
    }

    for (auto it = body_tracking.begin(); it != body_tracking.end(); )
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

    // 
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

std::vector<sp::ecs::Entity> CollisionSystem::queryArea(glm::dvec2 lowerBound, glm::dvec2 upperBound)
{
    std::vector<sp::ecs::Entity> list;
    if (lowerBound.x > upperBound.x) std::swap(lowerBound.x, upperBound.x);
    if (lowerBound.y > upperBound.y) std::swap(lowerBound.y, upperBound.y);
    // The AABB is float and relative to the query origin. Passing the lower
    // corner (in double) as origin keeps bounds small and precise at any
    // world distance; widen outward so float rounding never drops a shape.
    b2Pos origin = v2bPos(lowerBound);
    b2AABB aabb;
    double width = (upperBound.x - lowerBound.x) / static_cast<double>(BOX2D_SCALE);
    double height = (upperBound.y - lowerBound.y) / static_cast<double>(BOX2D_SCALE);
    aabb.lowerBound = b2Vec2{b2RoundDownFloat(0.0), b2RoundDownFloat(0.0)};
    aabb.upperBound = b2Vec2{b2RoundUpFloat(width), b2RoundUpFloat(height)};
    if (B2_IS_NON_NULL(worldId))
        b2World_OverlapAABB(worldId, origin, aabb, b2DefaultQueryFilter(), queryCallback, &list);

    return list;
}

RayCastResult CollisionSystem::rayCast(glm::dvec2 origin, glm::vec2 direction, float max_distance,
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

        // Subtract positions in double, then work in the entity's local frame.
        const glm::dvec2 delta = origin - transform.getPosition();
        const double reach = static_cast<double>(max_distance) + static_cast<double>(physics.getLargestDimension());
        if (delta.x * delta.x + delta.y * delta.y > reach * reach) continue;
        const glm::vec2 local_origin = toVec2(rotateVec2(delta, -transform.getRotation()));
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
        result.point = origin + toDVec2(direction) * static_cast<double>(hit_fraction);
        result.normal = rotateVec2(local_normal, transform.getRotation());
    }

    return result;
}

std::vector<sp::ecs::Entity> TransformQuery::queryArea(glm::dvec2 lowerBound, glm::dvec2 upperBound)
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
}
