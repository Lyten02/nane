#include "project_plugin_host.hpp"
#include "project_plugins.hpp"
#include "runtime_assets.hpp"
#include <set>
#include "physics_simulation.hpp"
#include "gameplay_session.hpp"
#include "input_actions.hpp"
#include "scene_document.hpp"

#include <chrono>
#include <iostream>
#include <stdexcept>

namespace {
using namespace nane;
using namespace nane::plugins;
void require(bool ok) {
    if (!ok) throw std::runtime_error("Plugin integration check failed");
}
void test_simulation(NaneServices services) {
    const auto expect = [](bool ok, const char* why) { if (!ok) throw std::runtime_error(why); };
    const auto length = [](NaneVector3 v) { return glm::length(glm::vec3(v.x,v.y,v.z)); };

    {
        PhysicsSimulation world(services);
        const auto floor = world.add_static_box({0,-.1f,0}, {4,.1f,4});
        const auto ball = world.add_ball({0,1,1}, .24f, {0,2,-3});
        const auto curtain = world.add_curtain({-.45f,1.65f,0}, 4, 4, .3f);
        std::array<NaneVector3,16> points{};
        NaneVector3 p{};
        bool healthy = floor != world.invalid && ball != world.invalid && curtain != world.invalid;
        float swing = 0;
        for (unsigned i=0;i<120;++i) {
            healthy &= world.advance(1.f/120.f) && world.cloth_vertices(curtain,points);
            swing = std::max(swing,std::abs(points[10].z));
        }
        expect(healthy && swing > .01f, "Jolt ball deflects the suspended cloth");
        expect(glm::length(glm::vec3(points[0].x,points[0].y,points[0].z)-glm::vec3(-.45f,1.65f,0)) < .0001f, "Pinned cloth edge stays at its anchor");
        expect(world.position(ball,p) && p.y >= .22f, "Jolt sphere remains over the floor");
        expect(!world.position(0x80000000U,p) && !world.advance(-1), "Invalid Jolt handles and delta are rejected");

        const std::array<NaneGuide,3> guides{{
            {{.08f,.14f,0},{.15f,.07f,-.02f}},{{-.08f,.14f,0},{-.15f,.07f,-.02f}},{{0,.14f,-.09f},{0,.05f,-.17f}}
        }};
        CardHair groom(services, guides);
        float peak = 0;
        for (unsigned i=0;i<120;++i) {
            const auto offsets = groom.update({.13f*std::sin(i*.09f),1.6f,0},{0,0,0,1},1.f/60);
            for (const auto offset : offsets) { const auto d=length(offset); healthy &= std::isfinite(d) && d < .0351f; peak=std::max(peak,d); }
        }
        expect(healthy && peak > .001f, "Jolt hair responds to animated roots with bounded finite tip offsets");
        groom.reset();
        expect(length(groom.update({100,0,0},{0,0,0,1},0)[0]) < .003f, "Hair resets after a teleport");
    }
}
struct Project {
    fs::path root = fs::temp_directory_path() /
        ("nane_providers_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    Project() { require(fs::create_directory(root)); }
    ~Project() noexcept {
        std::error_code ec;
        fs::remove_all(root, ec);
        if (ec) std::fprintf(stderr, "Failed to remove test project\n");
    }
    Json packages = Json::object();
    void add(std::string id, const fs::path& dll, Json deps = Json::array()) {
        auto& p = packages[id];
        p = {{"engine", "*"}, {"version", "1.0.0"}, {"direct", true}, {"enabled", true},
             {"binary", digest(dll)}, {"dependencies", std::move(deps)}};
        const auto dest = binary_path(root, p);
        fs::create_directories(dest.parent_path());
        fs::copy_file(dll, dest);
        save();
    }
    void save() const { write_json(root / lock_name, Json{{"format", 1}, {"packages", packages}}); }
};

void test_standard(FramePluginServices& frame, const std::set<std::string>& expected) {
    Project project;
    const auto bin = executable_directory().value();
    const auto packages = resolve(read_project(project.root), bin);
    require(packages.size() == expected.size() && active(packages).size() == expected.size());
    {
        ProjectPluginHost host;
        host.load(project.root, frame, true);
        const auto s = host.services();
        const auto has = [&](const char* name) { return s.find && s.find(s.context, name, 1, 1); };
        for (const auto& id : expected) {
            require(packages.at(id).at("standard") == true);
            require(digest(standard_binary(bin, id)) == packages.at(id).at("binary").get<std::string>());
            if (id == "jolt") {
                require(has("nane.physics") && has("nane.hair"));
                test_simulation(s);
            } else if (id == "snow") {
                require(has("nane.weather.snow") && nane_service<WeatherChannelV1>(s,"nane.weather.snow"));
            } else if (id == "scatter") {
                require(has("nane.vegetation.scatter"));
            } else {
                const auto service = (id == "weather" || id == "vegetation" || id == "landscape" || id == "team"
                                      ? "nane." : "nane.weather.") + id;
                require(has(service.c_str()));
            }
        }
        require(!s.at || !s.at(s.context, static_cast<uint32_t>(expected.size() + expected.count("jolt"))));
    }
    require(!fs::exists(project.root / lock_name));
    const auto select = [&](const Json& prefs) {
        write_json(project.root / lock_name, Json{{"format", 1}, {"packages", Json::object()}, {"standard", prefs}});
    };
    if (expected.contains("team")) {
        require(packages.at("team").value("development", false));
        const auto output = project.root / "ship";
        fs::create_directory(output);
        ship(project.root, output, bin);
        require(!resolve(read_project(output), bin).at("team").at("enabled").get<bool>());
        select({{"team", false}});
        ProjectPluginHost disabled;
        disabled.load(project.root, frame, true);
        const auto services = disabled.services();
        require(!services.find || !services.find(services.context, "nane.team", 1, 1));
    }
    if (expected.contains("snow")) {
        select({{"snow", false}});
        ProjectPluginHost host;
        host.load(project.root, frame, false);
        const auto s = host.services();
        require(!nane_service<WeatherChannelV1>(s,"nane.weather.snow") && s.find && s.find(s.context, "nane.weather", 1, 1));
    }
    select({{"weather", false}, {"vegetation", false}});
    {
        ProjectPluginHost host;
        host.load(project.root, frame, false);
        const auto s = host.services();
        require(!nane_service<WeatherChannelV1>(s,"nane.weather.snow"));
        require(!s.find || (!s.find(s.context, "nane.weather", 1, 1) &&
                            !s.find(s.context, "nane.weather.storm", 1, 1) &&
                            !s.find(s.context, "nane.vegetation.scatter", 1, 1)));
        require(bool(s.find && s.find(s.context, "nane.landscape", 1, 1)) == expected.contains("landscape"));
    }
    select({{"*", false}});
    ProjectPluginHost empty;
    empty.load(project.root, frame, false);
    require(!empty.services().find);
}
}

int main(int argc, char** argv) try {
    using namespace nane;
    require(argc >= 2);
    SceneDocument scene;
    GameplaySession session;
    InputActionSystem input;
    FramePluginServices frame{scene, session, input};
    if (std::string_view(argv[1]) == "--standard") {
        test_standard(frame, std::set<std::string>(argv + 2, argv + argc));
        return 0;
    }
    require(argc >= 3);
    Project fixture;
    auto rejected = [&] {
        ProjectPluginHost host;
        try { host.load(fixture.root, frame, false); }
        catch (const std::runtime_error&) { require(!host.services().find); return; }
        throw std::runtime_error("Invalid plugin graph was accepted");
    };
    require(!PhysicsSimulation(NaneServices{}));
    fixture.add("consumer", argv[2]);
    rejected();
    fixture.add("probe", argv[1]);
    auto& consumer = fixture.packages["consumer"];
    consumer["dependencies"].push_back({{"id","probe"}, {"version","1.0.0"}});
    fixture.save();
    for (int i = 0; i < 3; ++i) {
        ProjectPluginHost host;
        host.load(fixture.root, frame, i == 0);
        const auto s = host.services();
        require(s.at && s.at(s.context, 0) && s.at(s.context, 1) && !s.at(s.context, 2));
        require(s.find && !s.find(s.context, NANE_PHYSICS_SERVICE, 2, 1) &&
                !s.find(s.context, NANE_PHYSICS_SERVICE, 1, sizeof(NanePhysicsV1) + 1));
        PhysicsSimulation world(s);
        const auto body = world.add_ball({1,0,0}, 1, {0,2,0});
        NaneVector3 p{};
        require(world.advance(1.5F) && world.position(body,p) && p.x == 1 && p.y == 3);
        require(world.add_curtain({}, 2, 2, 1) == world.invalid);
    }
    if (argc >= 5) {
        fixture.add("weather", argv[4]);
        consumer["dependencies"].push_back({{"id", "weather"}, {"version", "1.0.0"}});
        fixture.save();
        ProjectPluginHost host;
        host.load(fixture.root, frame, false);
        WeatherSystem weather(host.services());
        WeatherSettings settings;
        settings.rain.enabled = settings.snow.enabled = true;
        weather.reset(settings);
        require(weather.sea_state() == .875F && settings.sea_state == default_sea_state);
        require(!weather.rainfall() && !weather.snowfall());
    }
    consumer["version"] = "1.0.1";
    fixture.save();
    rejected(); // already-started provider must be rolled back
    if (argc >= 4) {
        fixture.add("jolt", argv[3]);
        consumer["version"] = "1.0.0";
        fixture.save();
        rejected(); // two providers for one service
        fixture.packages.erase("probe");
        consumer["dependencies"][0]["id"] = "jolt";
        fixture.save();
        for (int i = 0; i < 3; ++i) {
            ProjectPluginHost host;
            host.load(fixture.root, frame, false);
            test_simulation(host.services());
        }
    }
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
