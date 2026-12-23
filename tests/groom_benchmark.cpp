// Render the published model in an isolated scene with no Studio or MCP traffic.
// Arguments: root relative-model [frames] [yaw] [distance] [image] [pitch] [height] [vertex-format].
#include "renderer.hpp"
#include "cooked_model_asset.hpp"
#include "scene_document.hpp"
#include "png_encoder.hpp"
#include "exposure.hpp"
#include "nane_weather.hpp"
#include "provider_project.hpp"

#include <SDL3/SDL.h>
#include <glm/gtc/matrix_transform.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <numeric>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {
using namespace nane;
using Clock = std::chrono::steady_clock;
using Json = nlohmann::json;
struct Video {
    Video() {
        if (!SDL_Init(SDL_INIT_VIDEO)) throw std::runtime_error(SDL_GetError());
    }
    ~Video() noexcept { SDL_Quit(); }
    Video(const Video&) = delete;
    Video& operator=(const Video&) = delete;
};

bool enabled(const char* key) {
    const char* value=SDL_getenv(key);
    return value && std::string_view(value)=="1";
}

void check(bool ok, std::string_view message) {
    if (!ok) throw std::runtime_error(std::string(message));
}

Json run(int argc, char** argv) {
    if (argc<3) throw std::runtime_error("Usage: nane_groom_benchmark <asset_root> <relative_model> [frames] [yaw] [distance] [png] [pitch] [height] [packed|full]");
    const std::filesystem::path root=std::filesystem::absolute(argv[1]);
    const std::string model=argv[2];
    const int count=argc>3?std::clamp(std::stoi(argv[3]),30,10000):450;
    const float yaw=glm::radians(argc>4?std::stof(argv[4]):25.F);
    const float dist=argc>5?std::stof(argv[5]):.59F;
    const bool capture=argc>6 && std::string_view(argv[6])!="-";
    const float pitch=glm::radians(argc>7?std::stof(argv[7]):4.F);
    const float height=argc>8?std::stof(argv[8]):1.605F;
    check(std::isfinite(yaw) && std::isfinite(pitch) && std::isfinite(height) &&
          std::isfinite(dist) && dist>0.F,"Invalid orbit camera");
    int resolution=720;
    if (const auto* value=SDL_getenv("NANE_BENCH_RESOLUTION")) {
        const std::string_view token(value);
        if (token=="1080p") resolution=1080;
        else if (token=="1440p") resolution=1440;
        else if (token=="2160p") resolution=2160;
        else check(token=="720p","Use 720p, 1080p, 1440p or 2160p");
    }
    const auto format=argc>9 && std::string_view(argv[9])=="full"?ModelVertexFormat::float32:ModelVertexFormat::packed;
    auto asset=load_cooked_model_asset(root,model);
    if (!asset) throw std::runtime_error(asset.error().message);
    check(asset->is_skinned(),"Expected a skinned character");
    std::vector<glm::mat4> bones(asset->skeleton.bones.size(),glm::mat4(1));
    const auto& tfx=asset->tressfx;
    Video video;
    std::unique_ptr<SDL_Window,decltype(&SDL_DestroyWindow)> window(SDL_CreateWindow(
        "Nane groom benchmark",resolution*16/9,resolution,Renderer::window_flags()|SDL_WINDOW_HIDDEN),SDL_DestroyWindow);
    if (!window) throw std::runtime_error(SDL_GetError());
    const bool cloud_bake=enabled("NANE_BENCH_CLOUD_BAKE");
    const char* app_root=cloud_bake ? SDL_GetBasePath() : nullptr;
    check(!cloud_bake || app_root,"Cannot resolve the benchmark plugin directory");
    const ProviderProject providers(app_root ? std::filesystem::path(app_root)/"plugins" : std::filesystem::path{});
    Renderer renderer;
    LightingSettings lights{};
    const bool relight=cloud_bake || enabled("NANE_BENCH_RELIGHT");
    lights.dynamic=relight;
    lights.voxel_gi=relight;
    if (relight) lights.gi_update_hz=120.F;
    lights.cycle=false;
    lights.hour=13.;
    AntiAliasingSettings aa{.method=AntiAliasingMethod::smaa,.smaa_quality=SmaaQuality::medium};
    if (const auto* value=SDL_getenv("NANE_BENCH_AA")) {
        const std::string_view token(value);
        if (token=="t2x") aa.smaa_mode=SmaaMode::t2x;
        else {
            for (const auto mode:{AntiAliasingMethod::off,AntiAliasingMethod::fsr3,
                AntiAliasingMethod::msaa2x,AntiAliasingMethod::msaa4x})
                if (to_token(mode)==token) aa.method=mode;
            check(to_token(aa.method)==token,"Unknown benchmark AA mode");
        }
    }
    renderer.initialize(window.get(),default_validation_enabled || enabled("NANE_BENCH_VALIDATION"),
        PresentPreference::immediate,RunMode::scene,1,0,
        aa,
        capture,false,true,lights,RenderFixture::none,format);
    const auto device=renderer.device_info();
    if (cloud_bake) {
        check(providers.services.find,"Cloud test needs the standard weather and clouds plugins");
        renderer.bind_project_services(providers.services);
        renderer.reset_weather(WeatherSettings{});
    }
    if (relight) check(renderer.set_local_light_backend(LocalLightBackend::clustered),
                       "Clustered lights unavailable");
    if (const auto* custom=SDL_getenv("NANE_BENCH_FIBER_FRACTION")) {
        auto settings=renderer.hair_render_settings();
        settings.fiber_fraction=std::stof(custom);
        check(renderer.set_hair_render_settings(settings),"Invalid hair detail fraction");
    }
    check(device.gpu_timestamps,"GPU timestamps unavailable");
    ExposureSettings exposure{};
    exposure.mode=ExposureMode::fixed;
    exposure.compensation_ev=.15F;
    check(renderer.set_exposure_settings(exposure),"Exposure unavailable");
    static_cast<void>(renderer.set_tone_mapper(ToneMapper::gt7));
    const bool weighted=enabled("NANE_BENCH_WBOIT");
    renderer.set_weighted_transparency(weighted);
    static_cast<void>(renderer.set_subsurface_mode(weighted||enabled("NANE_BENCH_NO_SSS") ?
        SubsurfaceMode::off : SubsurfaceMode::full_resolution));
    renderer.set_vertical_fov_degrees(34.F);
    SceneDocument scene;
    if (relight) static_cast<void>(scene.create_node("Sun",SceneNodeKind::directional_light));
    auto light=[&](glm::vec3 position,glm::vec3 color,float intensity) {
        const auto id=scene.create_node("Light",SceneNodeKind::point_light);
        auto& n=scene.node(id)->get();
        n.transform.translation=position;
        n.light.color=color;
        n.light.range=10.F;
        n.light.intensity_candela=intensity;
    };
    light({1.35F,2.8F,1.55F},{1,.91F,.81F},17);
    light({-1.65F,1.88F,2.2F},{.74F,.84F,1},5.5F);
    light({-1.1F,2.7F,-.9F},{.77F,.86F,1},13);
    // Stagger three rows along the view direction. Reuse the mesh and
    // animation input, but allocate independent skinning and hair histories.
    const bool crowd=enabled("NANE_BENCH_CROWD");
    const glm::vec3 right(std::cos(yaw),0,-std::sin(yaw));
    const glm::vec3 back(-std::sin(yaw),0,-std::cos(yaw));
    std::vector<SceneNodeId> actors;
    auto add_actor=[&](float x,float z) {
        const auto id=scene.create_node("Character",SceneNodeKind::model);
        auto& node=scene.node(id)->get();
        node.asset_path=model;
        node.transform.translation=x*right+z*back;
        actors.push_back(id);
    };
    add_actor(0,0);
    if (crowd) {
        for (const float side:{-1.F,1.F}) {
            add_actor(side*.86F,0.F);
            add_actor(side*.55F,2.F);
            add_actor(side*1.65F,2.F);
            add_actor(side*1.15F,5.F);
            add_actor(side*2.30F,5.F);
        }
        add_actor(0.F,5.F);
    }
    std::vector<SceneGpuInstance> cubes;
    std::vector<SceneModelInstance> models;
    std::vector<ScenePunctualLight> lamps;
    auto view=scene.build_render_view(cubes,models,lamps);
    check(!relight || view.sun_visible,"Relight benchmark requires a visible sun");
    view.diagnostic_hud=false;
    auto visibility=renderer.visibility_settings();
    if (enabled("NANE_BENCH_GPU")) visibility.backend=VisibilitySettings::Backend::gpu;
    if (enabled("NANE_BENCH_CPU")) visibility.backend=VisibilitySettings::Backend::cpu;
    visibility.lod=!enabled("NANE_BENCH_NO_LODS");
    renderer.set_visibility_settings(visibility);
    std::string error;
    if (!renderer.update_editor_scene(view,root,error)) throw std::runtime_error(error);
    const glm::vec3 at(0,height,.047F);
    const auto eye=at+dist*glm::vec3(std::sin(yaw)*std::cos(pitch),std::sin(pitch),std::cos(yaw)*std::cos(pitch));
    const auto camera=glm::lookAtRH(eye,at,{0,1,0});
    const bool frozen=enabled("NANE_BENCH_FROZEN");
    const bool head_only=enabled("NANE_BENCH_HEAD");
    const bool nod=enabled("NANE_BENCH_NOD");
    const bool lean=enabled("NANE_BENCH_LEAN");
    check(!(nod && lean) && (head_only || (!nod && !lean)),"Select one head motion and enable NANE_BENCH_HEAD");
    const bool node_motion=enabled("NANE_BENCH_NODE");
    check(!crowd || !node_motion,"Crowd playback uses bones, not node motion");
    const bool sequence=capture && enabled("NANE_BENCH_SEQUENCE");
    const auto direction=enabled("NANE_BENCH_REVERSE")?-1.F:1.F;
    const auto head=asset->skeleton.find_bone_index("Head");
    if (head_only) check(head>=0,"No head pivot for motion test");
    const auto pivot=head_only?glm::vec3(glm::inverse(asset->skeleton.bones[head].inverse_bind_matrix)[3]):
        glm::vec3(0);
    std::vector<std::uint8_t> animated(bones.size());
    for (std::size_t j=0;j<bones.size();++j) {
        const auto& name=asset->skeleton.bones[j].name;
        if (name.starts_with("morph:")) {
            if (enabled("NANE_BENCH_EXPRESSION")) {
                if (name.starts_with("morph:eyes_closed_")) bones[j][3].x=1.F;
                if (name.starts_with("morph:inner_brow_raiser_")) bones[j][3].x=.8F;
                if (name.starts_with("morph:lip_corner_puller_")) bones[j][3].x=.61F;
                if (name=="morph:jaw_drop") bones[j][3].x=.64F;
            }
            continue;
        }
        if (!head_only) animated[j]=1;
        else for (int i=int(j);i>=0;i=asset->skeleton.bones.at(i).parent_index) {
            if (i==head) {animated[j]=1; break;}
        }
    }
    auto draw=[&](int i) {
        const auto start=Clock::now();
        SDL_Event event{};
        while (SDL_PollEvent(&event)) {}
        const float phase=float(i%120)*(6.283185307F/120.F);
        if (cloud_bake) {
            WeatherSettings weather{};
            weather.clouds.enabled=true;
            weather.clouds.wind_speed=0.F;
            weather.clouds.coverage=.55F+.2F*std::sin(phase);
            renderer.set_weather(weather);
        }
        if (relight) {
            // Match the sun to the input pose rather than the measured FPS.
            lights.hour=13.+.75*std::sin(phase);
            check(renderer.set_lighting_settings(lights),"Cannot update the sun");
        }
        const float turn_angle=head_only?.57F*std::sin(phase)+.12F*std::sin(phase*3.F):.26F*std::sin(float(i)*.041F);
        const float angle=frozen?0.F:direction*turn_angle;
        const glm::vec3 axis=nod?glm::vec3(1,0,0):lean?glm::vec3(0,0,1):glm::vec3(0,1,0);
        const auto turn=glm::translate(glm::rotate(glm::translate(glm::mat4(1),pivot),angle,axis),-pivot);
        if (node_motion) {
            const auto rows=glm::transpose(turn);
            check(renderer.set_runtime_transform(actors.front(),TransformRows{rows[0],rows[1],rows[2]}),
                  "Failed to move the character node");
        } else for (std::size_t j=0;j<bones.size();++j)
            if (animated[j]) bones[j]=turn;
        for (const auto id:actors) renderer.set_skinned_model_pose(id,model,bones);
        FrameTimings frame{};
        check(renderer.draw_frame(frame,camera,nullptr),"Could not draw benchmark frame");
        frame.cpu_frame_ms=std::chrono::duration<double,std::milli>(Clock::now()-start).count();
        return frame;
    };
    constexpr int warm=120;
    for (int i=-warm;i<0;++i) draw(i);
    const auto warm_stats=renderer.lighting_statistics();
    check(renderer.skinning_active_node_count()==actors.size(),"Insufficient skinned actor capacity");
    std::vector<FrameTimings> frames(static_cast<std::size_t>(count));
    for (int i=0;i<count;++i) frames[i]=draw(i);
    const auto measured=renderer.lighting_statistics();
    const auto measured_updates=measured.radiance_updates-warm_stats.radiance_updates;
    const auto density=measured.cloud_density_bakes-warm_stats.cloud_density_bakes;
    const auto shadows=measured.cloud_shadow_bakes-warm_stats.cloud_shadow_bakes;
    check(!relight || measured_updates>0,"No GI relighting in the measurement window");
    check(!cloud_bake || (density>0 && shadows>0),"Cloud caches were not rebuilt in the measurement window");
    if (capture) {
        // Readback and PNG writing are outside the measured interval. A
        // sequence samples the fixed 60 Hz input every third submission.
        const int images=sequence?40:1;
        int written=0;
        for (int i=0;i<images*3+12 && written<images;++i) {
            if (!(i%3) && i/3<images) check(renderer.request_screenshot(),"Screenshot request failed");
            draw(sequence?i:0);
            if (auto shot=renderer.take_completed_screenshot()) {
                check(bool(*shot),shot->error);
                const auto bytes=encode_png_rgba(shot->rgba,shot->width,shot->height);
                check(bool(bytes),bytes.error);
                const auto path=sequence?std::string(argv[6])+"."+std::to_string(written)+".png":std::string(argv[6]);
                std::ofstream output(path,std::ios::binary);
                output.write(reinterpret_cast<const char*>(bytes.bytes.data()),std::streamsize(bytes.bytes.size()));
                output.close();
                check(bool(output),"Could not write screenshot");
                ++written;
            }
        }
        check(written==images,"Screenshot timed out");
    }
    const auto extent=renderer.output_extent();
    std::uint64_t triangles=0;
    for (const auto& part:asset->submeshes) triangles+=part.index_count/3;
    Json report{{"gpu",std::string(device.name)},{"driver",device.driver_version},{"frames",count},{"warmup",warm},
        {"aa",is_temporal_smaa(renderer.anti_aliasing())?"t2x":to_token(renderer.anti_aliasing().method)},
        {"wboit",renderer.weighted_transparency_active()},
        {"present_mode",renderer.present_mode_name()},{"offscreen",enabled("NANE_OFFSCREEN_CAPTURE")},
        {"validation",device.validation},{"width",extent.width},{"height",extent.height},{"camera_m",dist},
        {"actors",actors.size()},{"yaw_deg",glm::degrees(yaw)},{"pitch_deg",glm::degrees(pitch)},{"focus_y",height},
        {"guides",tfx.guides},{"particles",tfx.particles},{"followers",tfx.followers},{"vertices",asset->vertices.size()},
        {"fibers",tfx.fibers},{"fiber_radius",tfx.fiber_radius},{"fiber_distance",tfx.fiber_distance},
        {"runtime_fibers",tfx.fiber_count()*tfx.fiber_strips()+tfx.attached_fibers()},
        {"attached_fibers",tfx.attached_fibers()},
        {"triangles",triangles},{"frozen",frozen},{"node_motion",node_motion},
        {"motion_axis",nod?"pitch":lean?"roll":"yaw"},
        {"fixed_timestep",enabled("NANE_TRESSFX_FIXED_STEP")},
        {"gpu_visibility",renderer.gpu_visibility_active()},{"lod",visibility.lod},
        {"texture_bytes",renderer.editor_texture_gpu_bytes()},{"model_bytes",renderer.editor_model_gpu_bytes()}};
    for (const auto& part:asset->submeshes) {
        if (!part.name.starts_with("groom")) continue;
        auto& levels=report["lod_triangles"][part.name];
        for (const auto n:part.lod_count) levels.push_back(n/3);
    }
    report["relight"] = relight;
    report["radiance_updates"] = renderer.lighting_statistics().radiance_updates;
    report["measured_radiance_updates"] = measured_updates;
    report["measured_cloud_density_bakes"] = density;
    report["measured_cloud_shadow_bakes"] = shadows;
    report["local_light_backend"] = to_token(renderer.local_light_backend_actual());
    report["bindings"]=tfx.bindings.size();
    report["contacts"]=tfx.contacts.size();
    report["head_only"]=head_only;
    const auto hair = renderer.hair_draw_stats();
    report["hair_draw"] = {{"mode",to_token(renderer.hair_render_settings().mode)},
        {"fiber_fraction",renderer.hair_render_settings().fiber_fraction},
        {"simulated_nodes",hair.simulated_nodes},{"guides",hair.guides},{"fibers",hair.fibers}};
    for (const auto& part:renderer.visible_skinned_lods()) {
        if (part.material.find("groom")!=std::string_view::npos)
            report["visible_hair"].push_back({{"node",part.node.index},{"material",part.material},
                {"level",part.level},{"triangles",part.triangles}});
    }
    auto measure=[&](const char* name,double FrameTimings::* field) {
        std::vector<double> series;
        for (const auto& frame:frames) if (frame.*field>=0.) series.push_back(frame.*field);
        if (series.empty()) return;
        std::ranges::sort(series);
        const auto n=series.size();
        const auto average=std::accumulate(series.begin(),series.end(),0.)/double(n);
        report[name]={{"mean",average},{"p50",series[n/2]},{"p99",series[99*n/100]},{"count",n}};
        if (field==&FrameTimings::cpu_frame_ms) {
            const auto slow=std::max<std::size_t>(1,n/100);
            const auto tail=std::accumulate(series.end()-slow,series.end(),0.);
            report["fps"]=1000./average;
            report["low_1_percent"]=1000.*double(slow)/tail;
        }
    };
    measure("frame_ms",&FrameTimings::cpu_frame_ms);
    measure("gpu_ms",&FrameTimings::gpu_frame_ms);
    measure("hair_color_ms",&FrameTimings::gpu_hair_color_ms);
    measure("tressfx_ms",&FrameTimings::gpu_tressfx_ms);
    measure("voxel_light_ms",&FrameTimings::gpu_voxel_light_ms);
    measure("light_culling_ms",&FrameTimings::gpu_light_culling_ms);
    measure("shadow_ms",&FrameTimings::gpu_shadow_ms);
    measure("record_ms",&FrameTimings::command_record_ms);
    measure("submit_ms",&FrameTimings::queue_submit_ms);
    measure("fence_ms",&FrameTimings::fence_wait_ms);
    measure("acquire_ms",&FrameTimings::acquire_ms);
    measure("present_ms",&FrameTimings::present_ms);
    check(report.contains("gpu_ms"),"No valid GPU timings");
    renderer.shutdown();
    return report;
}
} // namespace

int main(int argc,char** argv) {
    try {
        std::cout << run(argc,argv).dump() << '\n';
        return 0;
    } catch (const std::exception& ex) {
        std::cerr << "Groom benchmark failed: " << ex.what() << '\n';
        return 1;
    }
}
