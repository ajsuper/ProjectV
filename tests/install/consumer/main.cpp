// Built by the `install_consumer` test against an installed ProjectV. It runs with no window: an
// application, the Scene bridge and physics, and a ball dropped for a second of simulated time. It also
// names the parts linked privately -- ENet and, with the UI built, RmlUi -- so a link that leaves them
// out of the install fails here rather than in a user's project.
#include "core/application.h"
#include "data_structures/scene.h"
#include "net/transport.h"
#include "runtime/physics.h"
#include "runtime/scene_bridge.h"
#ifdef PROJV_UI
#include "ui/user.h"
#endif

#ifdef PROJV_AUDIO
#include "audio/mixer.h"
#endif

#include <cstdio>
#include <vector>

int main() {
    using namespace projv;

    // Referenced, not called: enough for the linker to need ENet and RmlUi.
    volatile auto enet = &net::makeEnetTransport;
    (void)enet;
#ifdef PROJV_UI
    volatile auto rml = &ui::user::isOpen;
    (void)rml;
#endif

#ifdef PROJV_AUDIO
    // Run, not only linked: Steam Audio's library is loaded from beside the program.
    auto mixer = audio::Mixer::create({.device = false});
    std::vector<float> block(512);
    if (!mixer || !mixer->render(block)) return 1;
    std::printf("consumer: audio mixes, HRTF %s\n", mixer->hasHrtf() ? "in" : "out");
#endif

    Application app;
    double now = 0.0;
    app.clock = [&now] { return now; };
    app.world.ctx().emplace<Scene>();
    runtime::installSceneBridge(app);
    runtime::installPhysics(app);
    app.runStartup();

    Entity ball = app.world.create();
    app.world.emplace<Transform>(ball, Transform{core::vec3(0.0f, 10.0f, 0.0f)});
    RigidBody sphere;
    sphere.shape = RigidBody::Shape::Sphere;
    sphere.radius = 0.5f;
    app.world.emplace<RigidBody>(ball, sphere);

    for (int i = 0; i < 60; i++) {
        now += 1.0 / 60.0;
        app.runFrame();
    }
    app.runShutdown();

    const float y = runtime::bodyPose(app.world, ball).position.y;
    std::printf("consumer: the ball fell from 10 m to %.2f m in a second\n", y);
    return (y < 7.0f && y > 3.0f) ? 0 : 1;   // free fall: 10 - g/2 = 5.1 m
}
