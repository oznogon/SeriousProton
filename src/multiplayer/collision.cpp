#include "multiplayer/collision.h"
#include "ecs/query.h"
#include "ecs/multiplayer.h"
#include "components/collision.h"
#include "engine.h"

#include <glm/geometric.hpp>
#include <cmath>
#include <algorithm>


namespace sp::multiplayer {

// Rotation is replicated as a fixed-width uint16 over [0,360) instead of
// float degrees: 2 bytes instead of 4, at 360/65536 = 0.0055 degree
// resolution (sub-pixel for headings). Decoding yields [0,360), which the
// wrap-aware blend in setPositionFromReplication handles.
static uint16_t encodeRotation(float degrees)
{
    double n = std::fmod(std::fmod(static_cast<double>(degrees), 360.0) + 360.0, 360.0);
    uint32_t q = static_cast<uint32_t>(n * (65536.0 / 360.0));
    return static_cast<uint16_t>(std::min<uint32_t>(q, 65535));
}

static float decodeRotation(uint16_t q)
{
    return static_cast<float>(q) * (360.0f / 65536.0f);
}

void TransformReplication::onEntityDestroyed(uint32_t index)
{
    info.remove(index);
}

void TransformReplication::sendAll(sp::io::DataBuffer& packet)
{
    // Batched framing (one header per chunk, as in update()) instead of a
    // per-entity CMD + component_index prefix: saves ~3 B/entity on join.
    batch_buffer.clear();
    uint32_t count = 0;
    auto flush = [&]() {
        if (count == 0) return;
        if (count == 1)
            packet << CMD_ECS_SET_COMPONENT << component_index;
        else
            packet << CMD_ECS_SET_COMPONENT_BATCH << component_index << static_cast<uint16_t>(count);
        packet.write(batch_buffer);
        batch_buffer.clear();
        count = 0;
    };
    for(auto [entity, transform] : sp::ecs::Query<sp::Transform>())
    {
        auto p = transform.getPosition();
        auto r = transform.getRotation();
        batch_buffer << entity.getIndex() << p.x << p.y;
        batch_buffer.writeFixedU16(encodeRotation(r));
        count++;
        if (count >= 65535) flush();
    }
    flush();
}

void TransformReplication::update(sp::io::DataBuffer& packet)
{
    {
        batch_buffer.clear();
        uint16_t delete_count = 0;

        for(auto [index, data] : info) {
            if (!sp::ecs::Entity::forced(index, data).hasComponent<sp::Transform>()) {
                info.remove(index);
                batch_buffer << index;
                delete_count++;
            }
        }

        if (delete_count == 1) {
            packet << CMD_ECS_DEL_COMPONENT << component_index;
            packet.write(batch_buffer);
        } else if (delete_count > 1) {
            packet << CMD_ECS_DEL_COMPONENT_BATCH << component_index << delete_count;
            packet.write(batch_buffer);
        }
    }

    batch_buffer.clear();
    delta_buffer.clear();
    uint16_t update_count = 0;
    uint32_t delta_count = 0;
    auto now = engine->getElapsedTime();

    auto flush_delta = [&]() {
        if (delta_count == 0) return;
        packet << CMD_ECS_SET_COMPONENT_DELTA_BATCH << component_index << static_cast<uint16_t>(delta_count);
        packet.write(delta_buffer);
        delta_buffer.clear();
        delta_count = 0;
    };

    for(auto [entity, transform] : sp::ecs::Query<sp::Transform>()) {
        if (!info.has(entity.getIndex()) || transform.multiplayer_dirty) {
            auto p = transform.getPosition();
            auto r = transform.getRotation();
            const bool has_info = info.has(entity.getIndex());
            if (has_info) {
                auto position_delta = glm::length(p - transform.last_send_position);
                auto rotation_delta = std::abs(r - transform.last_send_rotation);
                if (position_delta < 0.5 && rotation_delta < 0.5f)
                    continue;
                auto time_between_updates = 1.0f - static_cast<float>(position_delta) / 200.0f - rotation_delta / 100.0f;
                if (time_between_updates < 0.05f)
                    time_between_updates = 0.05f;
                if (transform.last_send_time + time_between_updates > now)
                    continue;
            }
            // Absolute keyframe every 512 delta updates (bounds client-side
            // accumulation drift) and on first send; float deltas otherwise.
            bool keyframe = !has_info || transform.updates_since_keyframe >= 512;
            if (keyframe) {
                update_count++;
                batch_buffer << entity.getIndex() << p.x << p.y;
                batch_buffer.writeFixedU16(encodeRotation(r));
                transform.updates_since_keyframe = 0;
            } else {
                glm::dvec2 d = p - transform.last_send_position;
                delta_buffer << entity.getIndex() << static_cast<float>(d.x) << static_cast<float>(d.y);
                delta_buffer.writeFixedU16(encodeRotation(r));
                delta_count++;
                transform.updates_since_keyframe++;
                if (delta_count >= 65535) flush_delta();
            }

            info.set(entity.getIndex(), entity.getVersion());
            transform.multiplayer_dirty = false;
            transform.last_send_position = p;
            transform.last_send_rotation = r;
            transform.last_send_time = now;
        }
    }

    if (update_count == 1) {
        packet << CMD_ECS_SET_COMPONENT << component_index;
        packet.write(batch_buffer);
    } else if (update_count > 1) {
        packet << CMD_ECS_SET_COMPONENT_BATCH << component_index << update_count;
        packet.write(batch_buffer);
    }
    flush_delta();
}

void TransformReplication::receive(sp::ecs::Entity entity, sp::io::DataBuffer& packet)
{
    double x, y;
    uint16_t rq;
    packet >> x >> y;
    packet.readFixedU16(rq);
    auto& t = entity.getOrAddComponent<sp::Transform>();
    t.setPositionFromReplication({x, y}, decodeRotation(rq), engine->getElapsedTime());
}

void TransformReplication::receiveDelta(sp::ecs::Entity entity, sp::io::DataBuffer& packet)
{
    float dx, dy;
    uint16_t rq;
    packet >> dx >> dy;
    packet.readFixedU16(rq);
    auto& t = entity.getOrAddComponent<sp::Transform>();
    t.setPositionFromReplicationDelta({static_cast<double>(dx), static_cast<double>(dy)}, decodeRotation(rq), engine->getElapsedTime());
}

void TransformReplication::remove(sp::ecs::Entity entity)
{
    entity.removeComponent<sp::Transform>();
}

void PhysicsReplication::onEntityDestroyed(uint32_t index)
{
    info.remove(index);
}

void PhysicsReplication::sendAll(sp::io::DataBuffer& packet)
{
    // Batched framing (see TransformReplication::sendAll).
    sp::io::DataBuffer batch;
    uint32_t count = 0;
    auto flush = [&]() {
        if (count == 0) return;
        if (count == 1)
            packet << CMD_ECS_SET_COMPONENT << component_index;
        else
            packet << CMD_ECS_SET_COMPONENT_BATCH << component_index << static_cast<uint16_t>(count);
        packet.write(batch);
        batch.clear();
        count = 0;
    };
    for(auto [entity, physics] : sp::ecs::Query<sp::Physics>())
    {
        batch << entity.getIndex();
        batch << uint32_t(3) << physics.type << physics.shape << physics.size.x << physics.size.y;
        batch << physics.linear_velocity.x << physics.linear_velocity.y << physics.angular_velocity;
        count++;
        if (count >= 65535) flush();
    }
    flush();
}

void PhysicsReplication::update(sp::io::DataBuffer& packet)
{
    for(auto [index, data] : info) {
        if (!sp::ecs::Entity::forced(index, data.version).hasComponent<sp::Physics>()) {
            info.remove(index);
            packet << CMD_ECS_DEL_COMPONENT << component_index << index;
        }
    }
    for(auto [entity, physics] : sp::ecs::Query<sp::Physics>()) {
        if (!info.has(entity.getIndex()) || physics.multiplayer_dirty) {
            info.set(entity.getIndex(), {entity.getVersion(), physics.linear_velocity, physics.angular_velocity});
            packet << CMD_ECS_SET_COMPONENT << component_index << entity.getIndex();
            packet << uint32_t(3) << physics.type << physics.shape << physics.size.x << physics.size.y;
            packet << physics.linear_velocity.x << physics.linear_velocity.y << physics.angular_velocity;
            physics.multiplayer_dirty = false;
        } else {
            auto& i = info.get(entity.getIndex());
            if (glm::length2(i.velocity - physics.linear_velocity) > 5.0f || glm::length2(i.angular_velocity - physics.angular_velocity) > 5.0f) {
                info.set(entity.getIndex(), {entity.getVersion(), physics.linear_velocity, physics.angular_velocity});
                packet << CMD_ECS_SET_COMPONENT << component_index << entity.getIndex();
                packet << uint32_t(2U) << physics.linear_velocity.x << physics.linear_velocity.y << physics.angular_velocity;
            }
        }
    }
}

void PhysicsReplication::receive(sp::ecs::Entity entity, sp::io::DataBuffer& packet)
{
    auto [flags] = packet.read<uint32_t>();
    auto& p = entity.getOrAddComponent<sp::Physics>();
    if (flags & 1U) {
        auto [type, shape, w, h] = packet.read<sp::Physics::Type, sp::Physics::Shape, float, float>();
        switch(shape) {
        case sp::Physics::Shape::Circle:
            p.setCircle(type, w);
            break;
        case sp::Physics::Shape::Rectangle:
            p.setRectangle(type, {w, h});
            break;
        }
    }
    if (flags & 2U) {
        auto [x, y, a] = packet.read<float, float, float>();
        p.setVelocity({x, y});
        p.setAngularVelocity(a);
    }
}

void PhysicsReplication::remove(sp::ecs::Entity entity)
{
    entity.removeComponent<sp::Physics>();
}

}
