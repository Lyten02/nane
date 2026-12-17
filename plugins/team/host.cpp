#include "host.hpp"
#include "weather_json.hpp"
#include <glm/gtc/type_ptr.hpp>
#include <charconv>

namespace nane::team {
namespace {
using Json = nlohmann::json;
Json xyz(glm::vec3 v) {
    return {v.x, v.y, v.z};
}
Json settings(const Renderer& r) {
    const auto device = r.device_info();
    const auto output = r.output_extent(), render = r.render_extent();
    const auto& l = r.lighting_settings();
    const auto& f = r.fog_settings();
    const auto& v = r.visibility_settings();
    return {{"backend", device.backend},
            {"gpu", device.name},
            {"driver", device.driver_version},
            {"validation", device.validation},
            {"present", r.present_mode_name()},
            {"output", {output.width, output.height}},
            {"render", {render.width, render.height}},
            {"aa_requested", to_token(r.anti_aliasing_requested_method())},
            {"aa", to_string(r.anti_aliasing())},
            {"quality", r.anti_aliasing_quality_name()},
            {"sample_count", r.anti_aliasing_sample_count_actual()},
            {"vegetation_aa", r.vegetation_aa_active()},
            {"tone_mapper", to_token(r.tone_mapper())},
            {"exposure", to_token(r.exposure_mode_actual())},
            {"compensation_ev", r.exposure_settings().compensation_ev},
            {"camera_ev", r.camera_exposure_offset_ev()},
            {"grading", to_token(r.color_grading_actual())},
            {"subsurface", to_token(r.subsurface_mode_actual())},
            {"motion_blur", to_token(r.motion_blur_mode_actual())},
            {"bloom", r.bloom_enabled()},
            {"wireframe", r.wireframe()},
            {"wboit", r.weighted_transparency_active()},
            {"depth_prepass", to_token(r.depth_prepass_actual())},
            {"spom_materials", r.spom_material_count()},
            {"visibility", r.visibility_backend()},
            {"frustum", v.frustum},
            {"occlusion", v.occlusion},
            {"lod", v.lod},
            {"lod_error", v.lod_pixel_error},
            {"lod_fade", to_token(r.lod_fade_actual())},
            {"cluster_lod", r.cluster_lod_enabled()},
            {"mesh_shaders", r.mesh_shader_stats().enabled},
            {"clouds", r.clouds_active()},
            {"rain", r.rain_active()},
            {"snow", r.snow_active()},
            {"assets_pending", r.assets_pending()},
            {"texture_budget", r.texture_budget()},
            {"texture_evictions", r.texture_evictions()},
            {"reduced_textures", r.reduced_textures()},
            {"fog",
             {{"active", r.fog_active()},
              {"density", f.density},
              {"start", f.start_distance},
              {"end", f.maximum_distance}}},
            {"light",
             {{"dynamic", l.dynamic},
              {"hour", l.hour},
              {"cycle", l.cycle},
              {"sky", l.sky_intensity},
              {"shadows", v.dynamic_shadows},
              {"shadow_resolution", r.shadow_resolution()},
              {"shadow_format", r.shadow_depth_format()},
              {"local_lights", r.local_light_count()},
              {"local_backend", to_token(r.local_light_backend_actual())},
              {"voxel_gi", l.voxel_gi},
              {"gi_strength", l.gi_strength},
              {"gi_extent", l.gi_extent},
              {"gi_distance", gi_effective_distance(l)},
              {"gi_ready_cascades", r.lighting_statistics().ready_cascades}}}};
}
struct View {
    Host& host;
    Frame& frame;
    RenderGui& gui;
    Renderer& renderer;
    SceneDocument& scene;
    FlyCamera& camera;
    ScenePick selection;
    static const char* snapshot(void* self, bool asset) noexcept try {
        auto& [host, frame, gui, r, s, c, pick] = *static_cast<View*>(self);
        const auto size = r.output_extent();
        const float aspect = size.height ? float(size.width) / float(size.height) : 16.F / 9;
        Json j{{"scene", host.scene_name},
               {"mode", frame.mode == Mode::game ? "dev" : "editor"},
               {"engine", NANE_TEAM_ENGINE_VERSION},
               {"build", NANE_BUILD_TYPE},
               {"revision", s.content_revision()},
               {"eye", xyz(c.position())},
               {"forward", xyz(c.forward())},
               {"up", xyz(c.up())},
               {"right", xyz(c.right())},
               {"aspect", aspect},
               {"angles", {c.yaw_radians(), c.pitch_radians(), c.roll_radians()}},
               {"fov", r.vertical_fov_degrees()},
               {"near", camera_near},
               {"far", camera_far},
               {"renderer", settings(r)},
               {"weather", weather_json(s.weather)}};
        if (host.viewport_click) j["viewport_uv"] = {host.viewport_click->x, host.viewport_click->y};
        const auto direction = c.forward();
        float distance = 10;
        if (std::abs(direction.y) > .0001F) {
            const float t = -c.position().y / direction.y;
            if (t > 0 && t < camera_far) distance = t;
        }
        j["anchor"] = xyz(c.position() + distance * direction);
        if (asset) {
            if (host.asset.empty()) return nullptr;
            j["asset"] = host.asset;
            j["name"] = "Asset";
        } else if (const auto node = s.node(pick.node)) {
            const auto& n = node->get();
            const auto node_id = s.uuid(pick.node);
            if (!node_id) return nullptr;
            j["node_uuid"] = format_scene_uuid(*node_id);
            if (const auto parent = s.uuid(s.parent(pick.node))) j["parent_uuid"] = format_scene_uuid(*parent);
            j["placement"] = std::to_string(pick.placement);
            j["name"] = n.name;
            j["asset"] = n.asset_path;
            j["kind"] = to_string(n.kind);
            j["visible"] = n.visible;
            j["local"] = {{"translation", xyz(n.transform.translation)},
                          {"rotation", xyz(n.transform.rotation_degrees)},
                          {"scale", xyz(n.transform.scale)}};
            j["material"] = {{"metallic", n.material.metallic},
                             {"roughness", n.material.roughness},
                             {"model", to_token(n.material.model)},
                             {"base_color", xyz(n.material.base_color)}};
            if (const auto bounds = r.editor_node_bounds(pick.node, pick.placement)) {
                j["anchor"] = xyz(bounds->center);
                j["bounds_extent"] = xyz(bounds->extent);
            }
            const auto diagnostic = r.inspect_rendered_node(pick.node);
            if (diagnostic.in_runtime_transforms) {
                const auto& rows = diagnostic.runtime_current;
                j["runtime_origin"] = {rows.x.w, rows.y.w, rows.z.w};
            }
        } else
            j["name"] = "Scene";
        host.snapshot_text = j.dump();
        return host.snapshot_text.c_str();
    } catch (...) {
        return nullptr;
    }
    static bool restore(void* self, const char* json) noexcept try {
        auto& v = *static_cast<View*>(self);
        const auto j = Json::parse(json);
        if (j.at("scene") != v.host.scene_name || !v.frame.editable) return false;
        const auto p = j.at("eye").get<std::array<float, 3>>();
        const auto a = j.at("angles").get<std::array<float, 3>>();
        const float fov = j.at("fov").get<float>();
        for (float x : p)
            if (!std::isfinite(x) || std::abs(x) > 1e8F) return false;
        for (float x : a)
            if (!std::isfinite(x)) return false;
        if (!(fov >= minimum_camera_vertical_fov && fov <= maximum_camera_vertical_fov)) return false;
        ScenePick found;
        if (j.contains("node_uuid")) {
            const auto uuid = parse_scene_uuid(j.at("node_uuid").get<std::string>());
            if (!uuid) return false;
            found.node = v.scene.find_by_uuid(*uuid);
            if (!found.node) return false;
            const auto text = j.value("placement", "0");
            const auto result = std::from_chars(text.data(), text.data() + text.size(), found.placement);
            if (result.ec != std::errc{} || result.ptr != text.data() + text.size()) return false;
        }
        v.camera = FlyCamera({p[0], p[1], p[2]}, a[0], a[1], {}, a[2]);
        v.renderer.set_vertical_fov_degrees(fov);
        v.renderer.notify_camera_cut();
        v.host.picked = found;
        return true;
    } catch (...) {
        return false;
    }
};
} // namespace
void Host::bind(NaneServices services, const std::filesystem::path& root) {
    project_root = root;
    api = lookup(services);
    if (!root.empty() && api) session = api->create(root.c_str());
}
void Host::set_scene(const std::filesystem::path& path) {
    if (path == previous_path) return;
    previous_path = path;
    const auto u = path.lexically_relative(project_root).generic_u8string();
    scene_name.assign(reinterpret_cast<const char*>(u.data()), u.size());
}
void Host::draw(Frame& frame, RenderGui& gui, Renderer& renderer, SceneDocument& scene, FlyCamera& camera,
                const std::filesystem::path& path, ScenePick selection) {
    View view{*this, frame, gui, renderer, scene, camera, selection};
    frame.host = &view;
    frame.snapshot = View::snapshot;
    frame.restore = View::restore;
    frame.preview = [](void* ptr, const char* key, int w, int h, const unsigned char* data) noexcept {
        auto& v = *static_cast<View*>(ptr);
        return v.host.image.get(v.gui, key, w, h, data);
    };
    frame.action = std::exchange(action, Action::none);
    set_scene(path);
    frame.asset_path = canvas_path.c_str();
    frame.drop_point = drop_point;
    frame.scene_path = scene_name.c_str();
    std::copy_n(glm::value_ptr(camera.position()), 3, frame.eye);
    frame.angles[0] = camera.yaw_radians();
    frame.angles[1] = camera.pitch_radians();
    frame.angles[2] = camera.roll_radians();
    frame.fov = renderer.vertical_fov_degrees();
    frame.seed = seed.c_str();
    api->draw(*session, frame);
    dialog = frame.dialog;
    if (frame.action != Action::none) seed.clear();
}
} // namespace nane::team
