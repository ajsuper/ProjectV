#include "runtime/scene_bridge.h"

#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/quaternion.hpp>

#include "core/log.h"
#include "utils/scene_query.h"

namespace projv::runtime {
    namespace {
        // The bridge's own state, in world.ctx().
        struct BridgeState {
            uint64_t seenDeletions = 0;
        };

        Scene* sceneOf(World& world) {
            return world.ctx().find<Scene>();
        }

        void send(World& world, auto event) {
            if (Events* events = world.ctx().find<Events>()) events->send(event);
        }

        Transform transformOf(const ComponentRecord& record) {
            return Transform{record.localPosition, record.localRotation, record.localScale};
        }

        core::mat4 matrixOf(const Transform& t) {
            return glm::translate(core::mat4(1.0f), t.position) * glm::mat4_cast(t.rotation) *
                   glm::scale(core::mat4(1.0f), core::vec3(t.scale));
        }

        // ---- Signals ----

        void markDirty(World& world, Entity entity) {
            world.emplace_or_replace<TransformDirty>(entity);
        }

        // A new link takes its Transform from the component, so linking moves nothing. The dirty mark
        // that emplacing the Transform raises is cleared again: the values came *from* the Scene, and
        // writing them back would be a rebake for no change.
        void onLinked(World& world, Entity entity) {
            Scene* scene = sceneOf(world);
            const VoxelComponent& link = world.get<VoxelComponent>(entity);
            if (!scene || !utils::isComponentAlive(*scene, link.ref())) {
                core::error("scene bridge: entity {} links component {}, which is not alive - use "
                            "runtime::linkComponent, which refuses it",
                            static_cast<uint32_t>(entity), link.handle);
                return;
            }
            const ComponentRecord& record = scene->components[link.handle];
            Transform seeded = transformOf(record);
            world.emplace_or_replace<Transform>(entity, seeded);
            world.emplace_or_replace<WorldTransform>(entity, matrixOf(seeded));
            world.remove<TransformDirty>(entity);
        }

        // Unlinking applies the link's own policy. A component already deleted -- which is how the
        // bridge's deletion scan unlinks -- has nothing left to destroy.
        void onUnlinked(World& world, Entity entity) {
            const VoxelComponent& link = world.get<VoxelComponent>(entity);
            if (link.onUnlink != OnUnlink::Destroy) return;
            Scene* scene = sceneOf(world);
            if (scene && utils::isComponentAlive(*scene, link.ref())) {
                utils::deleteComponent(*scene, link.handle);
            }
        }

        // ---- The PostUpdate system ----

        void sync(Application& app) {
            World& world = app.world;
            Scene* scene = sceneOf(world);
            BridgeState& state = world.ctx().get<BridgeState>();

            // 1. Links whose component was deleted under them. Only looked for when something was
            //    deleted since the last frame, which is what Scene::deletions is for.
            if (scene && scene->deletions != state.seenDeletions) {
                state.seenDeletions = scene->deletions;
                std::vector<std::pair<Entity, ComponentHandle>> dead;
                for (auto [entity, link] : world.view<VoxelComponent>().each()) {
                    if (!utils::isComponentAlive(*scene, link.ref())) dead.push_back({entity, link.handle});
                }
                for (auto [entity, handle] : dead) {
                    world.remove<VoxelComponent>(entity);
                    send(world, ComponentDestroyed{entity, handle});
                }
            }

            // 2. Changed transforms into the Scene. Entity parenting does not exist yet, so a
            //    Transform is its own world transform (Root) or Scene-parent-local (Part), and both
            //    are written the same way: as the component's local transform.
            auto dirty = world.view<TransformDirty, Transform>();
            for (auto [entity, transform] : dirty.each()) {
                world.emplace_or_replace<WorldTransform>(entity, matrixOf(transform));
                const VoxelComponent* link = world.try_get<VoxelComponent>(entity);
                if (!link || !scene || !utils::isComponentAlive(*scene, link->ref())) continue;
                utils::setComponentTransform(*scene, link->handle, transform.position,
                                             transform.rotation, transform.scale);
            }
            world.clear<TransformDirty>();
        }
    }

    void installSceneBridge(Application& app) {
        World& world = app.world;
        if (app.hasModule("scene bridge") || world.ctx().contains<BridgeState>()) return;
        world.ctx().emplace<BridgeState>();
        // Deletions checked at the first sync: a bridge installed again finds links that went stale
        // while it was out.
        if (Scene* scene = sceneOf(world)) world.ctx().get<BridgeState>().seenDeletions = scene->deletions - 1;

        world.on_construct<VoxelComponent>().connect<&onLinked>();
        world.on_destroy<VoxelComponent>().connect<&onUnlinked>();
        world.on_construct<Transform>().connect<&markDirty>();
        world.on_update<Transform>().connect<&markDirty>();

        app.addSystem(Stage::PostUpdate, "scene bridge", sync, {.before = "", .after = "", .group = "scene bridge"});
        app.addModule("scene bridge", [](Application& a) {
            World& w = a.world;
            a.removeSystems("scene bridge");
            w.on_construct<VoxelComponent>().disconnect<&onLinked>();
            w.on_destroy<VoxelComponent>().disconnect<&onUnlinked>();
            w.on_construct<Transform>().disconnect<&markDirty>();
            w.on_update<Transform>().disconnect<&markDirty>();
            w.ctx().erase<BridgeState>();
        });
    }

    void uninstallSceneBridge(Application& app) { app.removeModule("scene bridge"); }

    Entity entityFor(const World& world, ComponentHandle component) {
        // By ref, not by handle: a link whose component was deleted, and not yet noticed by the
        // bridge's sync, still carries the handle -- and a new component may already sit in that row.
        const Scene* scene = world.ctx().find<Scene>();
        if (!scene || !utils::isComponentAlive(*scene, component)) return NullEntity;
        ComponentRef wanted = utils::refOf(*scene, component);
        for (auto [entity, link] : world.view<VoxelComponent>().each()) {
            if (link.ref() == wanted) return entity;
        }
        return NullEntity;
    }

    bool linkComponent(World& world, Entity entity, ComponentHandle component, LinkMode mode,
                       OnUnlink onUnlink) {
        Scene* scene = sceneOf(world);
        if (!scene) {
            core::error("linkComponent: there is no projv::Scene in world.ctx()");
            return false;
        }
        if (!world.ctx().contains<BridgeState>()) {
            core::error("linkComponent: the scene bridge is not installed (runtime::installSceneBridge)");
            return false;
        }
        if (!utils::isComponentAlive(*scene, component)) {
            core::error("linkComponent: component {} is not alive", component);
            return false;
        }
        if (mode == LinkMode::Root && scene->components[component].parent != INVALID_COMPONENT_HANDLE) {
            core::error("linkComponent: '{}' is inside an asset; a Root link needs a root component - "
                        "link it as a Part", scene->components[component].name);
            return false;
        }
        Entity existing = entityFor(world, component);
        if (existing != NullEntity && existing != entity) {
            core::error("linkComponent: '{}' is already linked to entity {}", scene->components[component].name,
                        static_cast<uint32_t>(existing));
            return false;
        }
        if (world.all_of<VoxelComponent>(entity)) world.remove<VoxelComponent>(entity);
        world.emplace<VoxelComponent>(entity, VoxelComponent{component, mode, onUnlink,
                                                             scene->components[component].generation});
        send(world, EntityLinked{entity, component});
        return true;
    }

    void unlinkComponent(World& world, Entity entity) {
        world.remove<VoxelComponent>(entity);
    }

    void reseedTransforms(World& world) {
        Scene* scene = sceneOf(world);
        if (!scene) return;
        std::vector<std::pair<Entity, Transform>> changed;
        for (auto [entity, link] : world.view<VoxelComponent>().each()) {
            if (!utils::isComponentAlive(*scene, link.ref())) continue;
            Transform fromScene = transformOf(scene->components[link.handle]);
            const Transform* current = world.try_get<Transform>(entity);
            bool same = current && current->position == fromScene.position &&
                        current->rotation == fromScene.rotation && current->scale == fromScene.scale;
            if (!same) changed.push_back({entity, fromScene});
        }
        for (auto [entity, transform] : changed) {
            world.emplace_or_replace<Transform>(entity, transform);
            world.emplace_or_replace<WorldTransform>(entity, matrixOf(transform));
            // Read from the Scene, so not written back to it.
            world.remove<TransformDirty>(entity);
            send(world, ComponentTransformChanged{entity, world.get<VoxelComponent>(entity).handle});
        }
    }

    Entity spawnComponent(World& world, ComponentHandle component, LinkMode mode, OnUnlink onUnlink) {
        Entity entity = world.create();
        if (!linkComponent(world, entity, component, mode, onUnlink)) {
            world.destroy(entity);
            return NullEntity;
        }
        return entity;
    }
}
