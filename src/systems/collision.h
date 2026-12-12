#pragma once

#include "ecs/entity.h"
#include <glm/vec2.hpp>
#include <functional>

namespace sp {

struct RayCastResult
{
    ecs::Entity entity;
    glm::dvec2 point{};
    glm::vec2 normal{};
    float fraction = 0.0f;

    bool hit() const { return static_cast<bool>(entity); }
};

class CollisionHandler
{
public:
    virtual void collision(sp::ecs::Entity a, sp::ecs::Entity b, float force) = 0;
};

class CollisionSystem
{
public:
    static void update(float delta);
    static void addHandler(CollisionHandler* handler) { handlers.push_back(handler); }

    // query all physics-enabled entities in an area
    static std::vector<sp::ecs::Entity> queryArea(glm::dvec2 lowerBound, glm::dvec2 upperBound);

    // Cast a ray against current ECS transforms and physics shapes, returning
    // the nearest accepted hit. The optional filter can reject entities.
    static RayCastResult rayCast(glm::dvec2 origin, glm::vec2 direction, float max_distance,
                                 const std::function<bool(sp::ecs::Entity)>& filter = {});
private:
    static std::vector<CollisionHandler*> handlers;
};

class TransformQuery
{
public:
    // query all entities in an area
    static std::vector<sp::ecs::Entity> queryArea(glm::dvec2 lowerBound, glm::dvec2 upperBound);
};

}
