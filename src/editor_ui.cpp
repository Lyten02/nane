#include "editor_ui.hpp"
#include "editor_panels.hpp"
#ifdef NANE_TEAM_UI
#include "drop.hpp"
#endif
#include "editor_thumbnails.hpp"
#include "editor_hierarchy.hpp"
#include "material_spom_json.hpp"
#include "editor_agents.hpp"

#include "asset_importer.hpp"
#include "cinematic_camera.hpp"
#include "cooked_audio_asset.hpp"
#include "cooked_model_asset.hpp"
#include "cutscene_sequencer.hpp"
#include "editor_scene_tools.hpp"
#include "vegetation_layer.hpp"
#include "vegetation_preset.hpp"
#include "gameplay_framework.hpp"
#include "navigation.hpp"
#include "open_level.hpp"
#include "npc_ai.hpp"
#include "project_system.hpp"
#include "renderer.hpp"
#include "renderer_gameplay_bridge.hpp"
#include "runtime_assets.hpp"
#include "scene_io.hpp"
#include "scene_uuid.hpp"
#include "sdl_input_bridge.hpp"
#include "sound_cue_io.hpp"
#include "fatal.hpp"

#include <imgui_impl_sdl3.h>
#include <imgui_internal.h>
#include <ImGuizmo.h>
#include <nlohmann/json.hpp>

#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/type_ptr.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <mutex>
#include <span>
#include <stop_token>
#include <string_view>
#include <thread>
#include <utility>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <commdlg.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace nane {

inline constexpr std::size_t maximum_import_sources = 128U;
inline constexpr std::size_t maximum_import_path_bytes = 32U * 1024U;

struct AssetImportUiState {
    struct Completion {
        std::filesystem::path source{};
        std::optional<AssetImportResult> result{};
        std::optional<AssetImportError> error{};
        std::optional<std::filesystem::path> generated_scene{};
    };
    OpenLevelSettings level{};
    int scatter_mode = 0;
    SceneNodeId layer_id{};
    std::shared_ptr<const VegetationLayer> applied_layer{};
    VegetationLayer layer_draft{};
    std::shared_ptr<const VegetationPreset> applied_preset{};
    VegetationPreset preset_draft{};
    SceneNodeId preset_id{};
    bool preset_dirty = false;
    std::string preset_error;
    int brush_density = 0;
    float brush_radius = 0.08F;
    bool layer_dirty = false;
    std::string mask_error;
    std::string heightmap_file, overview_file, detail_file;
    std::array<char,65> level_name{"highlands"};
    std::string level_status;
    std::filesystem::path generated_scene;

    std::vector<std::filesystem::path> sources{};
    std::filesystem::path destination_directory{};
    std::vector<Completion> completions{};
    std::array<char, maximum_import_path_bytes> source_path{};
    std::string status{};
    bool import_popup_requested = false;
    bool import_popup_open = false;
    bool results_window_open = false;
};

struct ExternalAssetDropState {
    ImVec2 minimum{};
    ImVec2 maximum{};
    std::vector<std::filesystem::path> sources{};
    SDL_WindowID window_id = 0U;
    bool region_valid = false;
    bool batch_active = false;
    bool hover = false;
};

enum class MaterialAlphaMode : std::uint8_t {
    opaque = 0U,
    mask = 1U,
    blend = 2U,
};

[[nodiscard]] constexpr std::string_view to_token(
    const MaterialAlphaMode mode) noexcept {
    switch (mode) {
    case MaterialAlphaMode::opaque: return "opaque";
    case MaterialAlphaMode::mask: return "mask";
    case MaterialAlphaMode::blend: return "blend";
    }
    return "opaque";
}

struct MaterialEditorUiState {
    nlohmann::json document{};
    std::filesystem::path relative_path{};
    std::filesystem::path absolute_path{};
    std::array<char, 256U> name{};
    std::array<char, max_audio_path_bytes + 1U> shoe_contact_sound{};
    PbrMaterial material{};
    MaterialTessellation tessellation{};
    MaterialAlphaMode alpha_mode = MaterialAlphaMode::opaque;
    float alpha_cutoff = 0.5F;
    bool double_sided = false;
    bool glass = false;
    bool packed_ao = false;
    bool has_displacement_texture = false;
    std::string error{};
    std::string status{};
    bool loaded = false;
    bool dirty = false;
    bool close_confirmation_requested = false;
};

[[nodiscard]] std::uint32_t compute_material_coverage(
    const MaterialEditorUiState& state) noexcept {
    std::uint32_t coverage = 0U;
    if (state.alpha_mode == MaterialAlphaMode::mask) {
        coverage = material_coverage_alpha_mask_bit;
    } else if (state.alpha_mode == MaterialAlphaMode::blend) {
        coverage = material_coverage_alpha_blend_bit;
    }
    if (state.glass) {
        coverage |= material_coverage_alpha_blend_bit | material_coverage_glass_bit;
    }
    if (state.double_sided) {
        coverage |= material_coverage_two_sided_bit;
    }
    if (state.packed_ao) {
        coverage |= material_coverage_packed_ao_bit;
    }
    if ((coverage & material_coverage_alpha_mask_bit) != 0U) {
        coverage |= static_cast<std::uint32_t>(std::lround(
            std::clamp(state.alpha_cutoff, 0.0F, 1.0F) * 65535.0F)) << 16U;
    }
    return coverage;
}

[[nodiscard]] SavedMaterialUpdate make_saved_material_update(
    const MaterialEditorUiState& state) {
    return SavedMaterialUpdate{
        .relative_path = state.relative_path.generic_string(),
        .material = state.material,
        .tessellation = state.tessellation,
        .coverage = compute_material_coverage(state),
    };
}

[[nodiscard]] MaterialEditorSnapshot make_material_snapshot(
    const MaterialEditorUiState& state) {
    return MaterialEditorSnapshot{
        .relative_path = state.relative_path.generic_string(),
        .name = std::string(state.name.data()),
        .displacement_texture = state.has_displacement_texture
            ? state.document["textures"]["displacement"].get<std::string>()
            : std::string{},
        .material = state.material,
        .tessellation = state.tessellation,
        .coverage = compute_material_coverage(state),
    };
}

struct AudioInputUiState {
    enum class CaptureMode : std::uint8_t {
        none,
        primary_key,
        secondary_key,
        gamepad_button,
    };

    std::optional<InputAction> capturing_action{};
    CaptureMode capture_mode = CaptureMode::none;
    GamepadState last_gamepad_for_capture{};
    std::string status{};
    std::string error{};
};

struct SequencerEditorUiState {
    enum class SelectionKind : std::uint8_t {
        none,
        camera_cut,
        camera_shake,
        property_track,
        animation_clip,
        audio_clip,
        subtitle,
        event_key,
    };

    enum class CameraSubCurve : std::uint8_t {
        fov = 0U,
        roll = 1U,
        exposure = 2U,
        focus_distance = 3U,
        rail_u = 4U,
    };

    struct CachedCameraWireframe {
        SceneNodeId id{};
        glm::mat4 world_matrix{1.0F};
    };

    CutsceneSequence sequence{};
    std::string relative_path{};
    std::array<char, max_scene_asset_path_bytes + 1U> path_buffer{};
    std::array<char, 96U> id_buffer{};
    std::array<char, 128U> title_buffer{};
    bool has_sequence = false;
    bool dirty = false;
    bool preview_active = false;
    bool preview_playing = false;
    bool files_scanned = false;
    bool needs_preview_eval = false;
    bool dragging_playhead = false;
    float playhead_seconds = 0.0F;
    float timeline_scroll_seconds = 0.0F;
    std::optional<SceneDocument> baseline_scene{};
    std::optional<FlyCamera> baseline_camera{};
    std::vector<SceneNodeId> previewed_anim_nodes{};
    std::vector<SceneWorldNode> wireframe_world_nodes{};
    std::vector<std::uint32_t> wireframe_ancestors{};
    std::vector<CachedCameraWireframe> wireframe_cameras{};
    std::uint64_t wireframe_scene_instance_id = 0U;
    std::uint64_t wireframe_content_revision = 0U;
    std::uint64_t wireframe_structure_revision = 0U;
    CutsceneEvalScratch eval_scratch{};
    CutsceneFrameResult last_eval_frame{};
    std::vector<std::string> available_files{};
    SelectionKind selection_kind = SelectionKind::none;
    std::size_t selected_track_index = 0U;
    std::size_t selected_key_index = 0U;
    CameraSubCurve camera_sub_curve = CameraSubCurve::fov;
    std::string pending_runtime_cutscene{};
    std::string status{};
    std::string error{};

    SequencerEditorUiState() {
        reset_to_default();
    }

    void reset_to_default(
        const std::string_view new_id = "sequence",
        const std::string_view new_title = "Cutscene",
        const float duration_sec = 5.0F,
        const float fps = 30.0F,
        const bool is_looping = false) {
        sequence = CutsceneSequence{};
        sequence.id = new_id.empty() ? std::string{"sequence"} : std::string{new_id};
        sequence.title = new_title.empty() ? std::string{"Cutscene"} : std::string{new_title};
        sequence.duration_seconds = std::clamp(duration_sec, 0.25F, 3600.0F);
        sequence.frame_rate = std::clamp(fps, 1.0F, 240.0F);
        sequence.looping = is_looping;
        sequence = sanitize_cutscene_sequence(std::move(sequence));
        relative_path = make_default_cutscene_relative_path(sequence.id);
        has_sequence = true;
        dirty = false;
        preview_active = false;
        preview_playing = false;
        needs_preview_eval = false;
        playhead_seconds = 0.0F;
        timeline_scroll_seconds = 0.0F;
        selection_kind = SelectionKind::none;
        selected_track_index = 0U;
        selected_key_index = 0U;
        eval_scratch.reset_frame_state();
        last_eval_frame = {};
        wireframe_cameras.clear();
        wireframe_scene_instance_id = 0U;
        wireframe_content_revision = 0U;
        wireframe_structure_revision = 0U;
        sync_buffers();
    }

    void sync_buffers() {
        path_buffer.fill('\0');
        const std::size_t path_copy = std::min(relative_path.size(), path_buffer.size() - 1U);
        std::memcpy(path_buffer.data(), relative_path.data(), path_copy);
        id_buffer.fill('\0');
        const std::size_t id_copy = std::min(sequence.id.size(), id_buffer.size() - 1U);
        std::memcpy(id_buffer.data(), sequence.id.data(), id_copy);
        title_buffer.fill('\0');
        const std::size_t title_copy = std::min(sequence.title.size(), title_buffer.size() - 1U);
        std::memcpy(title_buffer.data(), sequence.title.data(), title_copy);
    }
};

struct NavigationEditorUiState {
    NavMeshBakeSettings bake_settings{};
    NavigationRuntime preview_runtime{};
    std::string navmesh_relative_path{};
    std::array<char, max_scene_asset_path_bytes + 1U> navmesh_path_buf{};
    std::array<char, NpcAiComponent::bt_path_capacity> bt_path_buf{};
    std::array<char, 96U> bt_id_buf{};
    std::array<char, 128U> bt_title_buf{};
    glm::vec3 test_start{-4.0F, 0.0F, -4.0F};
    glm::vec3 test_goal{4.0F, 0.0F, 4.0F};
    NavPath last_test_path{};
    bool has_test_path = false;
    float test_noise_loudness = 1.25F;
    float test_noise_radius = 20.0F;
    std::uint64_t synced_scene_instance_id = 0U;
    std::uint64_t synced_content_revision = 0U;
    std::uint64_t synced_structure_revision = 0U;
    std::string status{};
    std::string error{};
    std::vector<SceneWorldNode> wireframe_world_nodes{};
    std::vector<std::uint32_t> wireframe_ancestors{};

    NavigationEditorUiState() {
        wireframe_world_nodes.reserve(256U);
        wireframe_ancestors.reserve(256U);
        constexpr std::string_view kDefaultNavPath = "navmesh/main.nanenav.json";
        constexpr std::string_view kDefaultBtPath = "ai/default_tactical.nanebt.json";
        constexpr std::string_view kDefaultBtId = "default_tactical";
        constexpr std::string_view kDefaultBtTitle = "Default Tactical NPC";
        std::memcpy(navmesh_path_buf.data(), kDefaultNavPath.data(), kDefaultNavPath.size());
        std::memcpy(bt_path_buf.data(), kDefaultBtPath.data(), kDefaultBtPath.size());
        std::memcpy(bt_id_buf.data(), kDefaultBtId.data(), kDefaultBtId.size());
        std::memcpy(bt_title_buf.data(), kDefaultBtTitle.data(), kDefaultBtTitle.size());
    }
};

class AssetImportWorker final {
public:
    struct Batch {
        std::vector<std::filesystem::path> sources{};
        ImportAssetOptions options{};
        std::optional<OpenLevelSettings> open_level{};
    };

    AssetImportWorker()
        : worker_([this](const std::stop_token stop_token) {
              run(stop_token);
          }) {}

    ~AssetImportWorker() {
        stop();
    }

    AssetImportWorker(const AssetImportWorker&) = delete;
    AssetImportWorker& operator=(const AssetImportWorker&) = delete;

    // Only the most recent directory matters. Imports have priority and are
    // the only jobs counted by busy(), so browsing never blocks Play.
    void request_thumbnails(thumbnails::Request request) {
        std::lock_guard lock(mutex_);
        if (stopping_) return;
        if (thumbnail_cancel_) thumbnail_cancel_->request_stop();
        thumbnail_cancel_.emplace();
        thumbnail_request_ = std::move(request);
        condition_.notify_one();
    }

    std::optional<thumbnails::Atlas> take_thumbnails() {
        if (!thumbnail_ready_.load(std::memory_order_acquire)) return {};
        std::lock_guard lock(mutex_);
        thumbnail_ready_.store(false, std::memory_order_release);
        return std::exchange(thumbnail_result_, std::nullopt);
    }

    [[nodiscard]] bool submit(Batch batch) {
        constexpr std::size_t maximum_pending_batches = 4U;
        std::lock_guard lock(mutex_);
        if (stopping_ ||
            failed_.load(std::memory_order_acquire) ||
            pending_.size() >= maximum_pending_batches) {
            return false;
        }
        pending_.push_back(std::move(batch));
        outstanding_batches_.fetch_add(
            1U, std::memory_order_release);
        condition_.notify_one();
        return true;
    }

    [[nodiscard]] bool drain(
        std::vector<AssetImportUiState::Completion>& output) {
        if (!completed_ready_.load(std::memory_order_acquire)) {
            return false;
        }
        std::lock_guard lock(mutex_);
        if (completed_.empty()) {
            completed_ready_.store(
                false, std::memory_order_release);
            return false;
        }
        output.clear();
        output.reserve(completed_.size());
        while (!completed_.empty()) {
            output.push_back(std::move(completed_.front()));
            completed_.pop_front();
        }
        completed_ready_.store(false, std::memory_order_release);
        return true;
    }

    [[nodiscard]] bool busy() const noexcept {
        return outstanding_batches_.load(
                   std::memory_order_acquire) != 0U;
    }

    [[nodiscard]] bool failed() const noexcept {
        return failed_.load(std::memory_order_acquire);
    }

    void stop() noexcept {
        {
            std::lock_guard lock(mutex_);
            stopping_ = true;
            if (thumbnail_cancel_) thumbnail_cancel_->request_stop();
        }
        worker_.request_stop();
        condition_.notify_all();
        if (worker_.joinable()) {
            worker_.join();
        }
        outstanding_batches_.store(0U, std::memory_order_release);
    }

private:
    void run(const std::stop_token stop_token) noexcept {
        try {
            run_throwing(stop_token);
        } catch (const std::exception& exception) {
            std::fprintf(
                stderr,
                "Asset import worker stopped after an exception: %s\n",
                exception.what());
            mark_failed();
        } catch (...) {
            std::fputs(
                "Asset import worker stopped after an unknown exception.\n",
                stderr);
            mark_failed();
        }
    }

    void mark_failed() noexcept {
        failed_.store(true, std::memory_order_release);
        try {
            std::lock_guard lock(mutex_);
            stopping_ = true;
            pending_.clear();
        } catch (...) {
            // An already-failing worker must never let an exception escape
            // its noexcept thread boundary.
        }
        outstanding_batches_.store(0U, std::memory_order_release);
        condition_.notify_all();
    }

    void run_throwing(const std::stop_token stop_token) {
        while (!stop_token.stop_requested()) {
            Batch batch;
            {
                std::unique_lock lock(mutex_);
                condition_.wait(
                    lock,
                    [this, &stop_token] {
                        return stopping_ ||
                            stop_token.stop_requested() ||
                            !pending_.empty() || thumbnail_request_.has_value();
                    });
                if (stopping_ || stop_token.stop_requested()) {
                    break;
                }
                if (pending_.empty()) {
                    auto request = std::move(*thumbnail_request_);
                    thumbnail_request_.reset();
                    const auto token = thumbnail_cancel_->get_token();
                    lock.unlock();
                    try {
                        auto result = thumbnails::prepare(request, token);
                        std::lock_guard publish(mutex_);
                        if (!token.stop_requested()) {
                            thumbnail_result_ = std::move(result);
                            thumbnail_ready_.store(true, std::memory_order_release);
                        }
                    } catch (const std::exception& e) {
                        std::fprintf(stderr, "Skipping model previews: %s\n", e.what());
                    }
                    continue;
                }
                batch = std::move(pending_.front());
                pending_.pop_front();
            }

            std::vector<AssetImportUiState::Completion>
                batch_completions;
            batch_completions.reserve(batch.sources.size());
            if (batch.open_level) {
                AssetImportUiState::Completion completion;
                auto& scene = completion.generated_scene.emplace();
                std::string error;
                if (!generate_open_level(batch.options.asset_root,*batch.open_level,scene,error))
                    completion.error = AssetImportError{.message=std::move(error)};
                batch_completions.push_back(std::move(completion));
            }
            for (const std::filesystem::path& source :
                 batch.sources) {
                if (stop_token.stop_requested()) {
                    break;
                }
                AssetImportUiState::Completion completion{
                    .source = source,
                };
                try {
                    auto outcome =
                        import_asset(source, batch.options);
                    if (outcome) {
                        completion.result =
                            std::move(outcome).value();
                    } else {
                        completion.error =
                            std::move(outcome).error();
                    }
                } catch (const std::exception& exception) {
                    completion.error = AssetImportError{
                        .code =
                            AssetImportErrorCode::filesystem_error,
                        .message =
                            "Asset importer raised an exception: " +
                            std::string(exception.what()),
                        .path = source,
                    };
                } catch (...) {
                    completion.error = AssetImportError{
                        .code =
                            AssetImportErrorCode::filesystem_error,
                        .message =
                            "Asset importer raised an unknown exception.",
                        .path = source,
                    };
                }
                batch_completions.push_back(
                    std::move(completion));
            }

            {
                std::lock_guard lock(mutex_);
                for (auto& completion : batch_completions) {
                    completed_.push_back(
                        std::move(completion));
                }
                completed_ready_.store(
                    !completed_.empty(),
                    std::memory_order_release);
            }
            outstanding_batches_.fetch_sub(
                1U, std::memory_order_release);
        }
    }

    mutable std::mutex mutex_{};
    std::condition_variable condition_{};
    std::optional<thumbnails::Request> thumbnail_request_;
    std::optional<std::stop_source> thumbnail_cancel_;
    std::optional<thumbnails::Atlas> thumbnail_result_;
    std::atomic<bool> thumbnail_ready_{false};
    std::deque<Batch> pending_{};
    std::deque<AssetImportUiState::Completion> completed_{};
    std::atomic<std::size_t> outstanding_batches_{0U};
    std::atomic<bool> completed_ready_{false};
    std::atomic<bool> failed_{false};
    bool stopping_ = false;
    // Must be last: the thread can observe every preceding member as soon
    // as it starts, and it is joined before those members are destroyed.
    std::jthread worker_{};
};

namespace {

[[nodiscard]] bool same_extent(
    const RenderExtent lhs,
    const RenderExtent rhs) noexcept {
    return lhs.width == rhs.width && lhs.height == rhs.height;
}

[[nodiscard]] glm::mat4 editor_projection(
    const float width,
    const float height,
    const float vertical_fov_degrees = camera_vertical_fov) noexcept {
    const float fov = std::clamp(
        std::isfinite(vertical_fov_degrees)
            ? vertical_fov_degrees
            : camera_vertical_fov,
        minimum_camera_vertical_fov,
        maximum_camera_vertical_fov);
    return glm::perspective(
        glm::radians(fov),
        width / std::max(height, 1.0F),
        camera_near,
        camera_far);
}

#if defined(NANE_EDITOR_WHITEBOX) || defined(NANE_TEAM_UI)
struct EditorViewportRay {
    glm::vec3 origin{};
    glm::vec3 direction{};
};

[[nodiscard]] std::optional<EditorViewportRay> viewport_ray(
    const ImVec2 mouse,
    const ImVec2 minimum,
    const ImVec2 maximum,
    const FlyCamera& camera,
    const float vertical_fov_degrees = camera_vertical_fov) noexcept {
    const float width = maximum.x - minimum.x;
    const float height = maximum.y - minimum.y;
    if (width <= 1.0F || height <= 1.0F ||
        mouse.x < minimum.x || mouse.x > maximum.x ||
        mouse.y < minimum.y || mouse.y > maximum.y) {
        return std::nullopt;
    }
    const float normalized_x =
        ((mouse.x - minimum.x) / width) * 2.0F - 1.0F;
    const float normalized_y =
        1.0F - ((mouse.y - minimum.y) / height) * 2.0F;
    const glm::mat4 inverse_view_projection = glm::inverse(
        editor_projection(width, height, vertical_fov_degrees) *
        camera.view_matrix());
    glm::vec4 far_point = inverse_view_projection * glm::vec4(
        normalized_x, normalized_y, 1.0F, 1.0F);
    if (!std::isfinite(far_point.w) ||
        std::abs(far_point.w) <= std::numeric_limits<float>::epsilon()) {
        return std::nullopt;
    }
    far_point /= far_point.w;
    const glm::vec3 direction =
        glm::vec3(far_point) - camera.position();
    const float length_squared = glm::dot(direction, direction);
    if (!std::isfinite(length_squared) || length_squared <= 0.0F) {
        return std::nullopt;
    }
    return EditorViewportRay{
        .origin = camera.position(),
        .direction = direction / std::sqrt(length_squared),
    };
}
#endif

[[nodiscard]] ImGuizmo::OPERATION imguizmo_operation(
    const EditorGizmoOperation operation) noexcept {
    switch (operation) {
    case EditorGizmoOperation::translate:
        return ImGuizmo::TRANSLATE;
    case EditorGizmoOperation::rotate:
        return ImGuizmo::ROTATE;
    case EditorGizmoOperation::scale:
        return ImGuizmo::SCALE;
    }
    return ImGuizmo::TRANSLATE;
}

[[nodiscard]] ImGuizmo::MODE imguizmo_space(
    const EditorGizmoSpace space) noexcept {
    return space == EditorGizmoSpace::local
        ? ImGuizmo::LOCAL
        : ImGuizmo::WORLD;
}

[[nodiscard]] const char* play_state_name(
    const EditorPlayState state) noexcept {
    switch (state) {
    case EditorPlayState::edit: return "EDIT";
    case EditorPlayState::playing: return "PLAYING";
    case EditorPlayState::paused: return "PAUSED";
    }
    return "UNKNOWN";
}

[[nodiscard]] EditorIcon node_icon(
    const SceneNodeKind kind) noexcept {
    switch (kind) {
    case SceneNodeKind::folder: return EditorIcon::folder;
    case SceneNodeKind::cube: return EditorIcon::cube;
    case SceneNodeKind::vegetation_preset:
    case SceneNodeKind::vegetation_layer:
    case SceneNodeKind::model: return EditorIcon::model;
    case SceneNodeKind::ground: return EditorIcon::ground;
    case SceneNodeKind::particle_emitter:
    case SceneNodeKind::projected_decal:
    case SceneNodeKind::lake:
    case SceneNodeKind::river:
    case SceneNodeKind::stream:
    case SceneNodeKind::ocean: return EditorIcon::ground;
    case SceneNodeKind::terrain: return EditorIcon::terrain;
    case SceneNodeKind::camera: return EditorIcon::camera;
    case SceneNodeKind::directional_light:
    case SceneNodeKind::point_light:
    case SceneNodeKind::spot_light:
        return EditorIcon::light;
    case SceneNodeKind::environment:
        return EditorIcon::environment;
    }
    return EditorIcon::cube;
}

[[nodiscard]] EditorIcon asset_icon(
    const AssetEntryKind kind) noexcept {
    switch (kind) {
    case AssetEntryKind::directory: return EditorIcon::folder;
    case AssetEntryKind::model: return EditorIcon::model;
    case AssetEntryKind::material: return EditorIcon::material;
    case AssetEntryKind::image: return EditorIcon::environment;
    case AssetEntryKind::shader: return EditorIcon::renderer;
    case AssetEntryKind::scene: return EditorIcon::cube;
    case AssetEntryKind::prefab: return EditorIcon::model;
    case AssetEntryKind::audio: return EditorIcon::play;
    case AssetEntryKind::sound_cue: return EditorIcon::play;
    case AssetEntryKind::animation: return EditorIcon::play;
    case AssetEntryKind::cutscene: return EditorIcon::camera;
    case AssetEntryKind::navmesh: return EditorIcon::environment;
    case AssetEntryKind::behavior_tree: return EditorIcon::cube;
    case AssetEntryKind::save_state: return EditorIcon::cube;
    case AssetEntryKind::binary: return EditorIcon::import_asset;
    case AssetEntryKind::other: return EditorIcon::import_asset;
    }
    return EditorIcon::import_asset;
}

inline constexpr std::uintmax_t maximum_material_file_bytes =
    1024U * 1024U;

bool edit_water_surface(OceanSettings& water, WaterKind kind, float sea_state) {
    constexpr auto clamp = ImGuiSliderFlags_AlwaysClamp;
    bool changed = ImGui::ColorEdit3("Water color", water.color.data());
    changed |= ImGui::DragFloat("Optical depth", &water.depth, 0.1F, 0, 1000, "%.2f m", clamp);
    changed |= ImGui::SliderFloat("Transparency", &water.transparency, 0, 1, "%.2f", clamp);
    changed |= ImGui::DragFloat("Wave height", &water.wave_height, 0.02F, 0, 10, "%.2f m", clamp);
    changed |= ImGui::DragFloat("Wavelength", &water.wave_length, 0.1F, 1, 200, "%.1f m", clamp);
    changed |= ImGui::SliderFloat("Wave speed", &water.wave_speed, 0, 10, "%.2fx", clamp);
    changed |= ImGui::SliderFloat("Wave direction", &water.wave_direction_degrees, 0, 360, "%.0f deg", clamp);
    ImGui::SetItemTooltip(kind == WaterKind::ocean ? "0 deg = world +X, 90 deg = world +Z." :
        "0 deg = across the water, 90 deg = along local +Z. Channel current always flows along +Z.");
    if (kind == WaterKind::ocean) {
        changed |= ImGui::Checkbox("Automatic wave variation", &water.auto_wave_variation);
        ImGui::SetItemTooltip("Crossing swells grow stronger as the sea gets rougher.");
        float variation = ocean_at_sea_state(water, sea_state).wave_variation;
        ImGui::BeginDisabled(water.auto_wave_variation);
        if (ImGui::SliderFloat("Wave variation", &variation, 0, 1, "%.2f", clamp)) {
            water.wave_variation = variation;
            changed = true;
        }
        ImGui::EndDisabled();
        ImGui::SetItemTooltip("At 0 the swell is regular. At 1 waves of different lengths and headings reinforce and cancel.");
    }
    changed |= ImGui::SliderFloat("Foam", &water.foam, 0, 1, "%.2f", clamp);
    changed |= ImGui::SliderFloat("Water sound volume", &water.sound_volume, 0, 1, "%.2f", clamp);
    ImGui::SetItemTooltip("Zero mutes this body. Waves, foam and current shape its sound.");
    if (kind == WaterKind::ocean) {
        changed |= ImGui::SliderFloat("Wave wash level", &water.sound_wash, 0, 2, "%.2fx", clamp);
        changed |= ImGui::SliderFloat("Breaker sound level", &water.sound_breakers, 0, 2, "%.2fx", clamp);
        changed |= ImGui::SliderFloat("Shore reflections", &water.shore_reflections, 0, 1, "%.2f", clamp);
    } else {
        changed |= ImGui::DragFloat("Width", &water.width, 0.1F, 0.1F, 10000, "%.1f m", clamp);
        changed |= ImGui::DragFloat("Length", &water.length, 0.1F, 0.1F, 10000, "%.1f m", clamp);
        if (kind != WaterKind::lake) {
            changed |= ImGui::SliderFloat("Current", &water.flow_speed, 0, 12, "%.2f m/s", clamp);
            changed |= ImGui::SliderFloat("Channel bend", &water.bend, -3, 3, "%.2f", clamp);
            ImGui::SetItemTooltip("The channel follows local +Z. Rotate the node to orient its flow or slope.");
        }
    }
    if (ImGui::Button("Reset water preset")) {
        water = water_preset(kind);
        changed = true;
    }
    return changed;
}

[[nodiscard]] const char* imported_asset_kind_name(
    const ImportedAssetKind kind) noexcept {
    switch (kind) {
    case ImportedAssetKind::model: return "Model";
    case ImportedAssetKind::material: return "Material";
    case ImportedAssetKind::texture: return "Texture";
    case ImportedAssetKind::mesh_binary: return "Mesh data";
    case ImportedAssetKind::skeleton: return "Skeleton";
    case ImportedAssetKind::animation: return "Animation";
    case ImportedAssetKind::audio: return "Audio";
    case ImportedAssetKind::source: return "Source";
    }
    return "Asset";
}

[[nodiscard]] bool path_escapes_asset_root(
    const std::filesystem::path& relative) {
    if (relative.is_absolute() || relative.has_root_name() ||
        relative.has_root_directory()) {
        return true;
    }
    for (const auto& component : relative.lexically_normal()) {
        if (component == "..") {
            return true;
        }
    }
    return false;
}

[[nodiscard]] std::filesystem::path path_from_utf8(
    const std::string_view text) {
    std::u8string encoded(text.size(), u8'\0');
    std::memcpy(encoded.data(), text.data(), text.size());
    return std::filesystem::path(std::move(encoded));
}

[[nodiscard]] std::string path_to_utf8(
    const std::filesystem::path& path) {
    const std::u8string encoded = path.generic_u8string();
    return std::string(
        reinterpret_cast<const char*>(encoded.data()),
        encoded.size());
}

[[nodiscard]] bool resolve_material_path(
    const std::filesystem::path& asset_root,
    const std::filesystem::path& relative_path,
    std::filesystem::path& absolute_path,
    std::string& error) {
    error.clear();
    if (asset_root.empty() || relative_path.empty() ||
        path_escapes_asset_root(relative_path)) {
        error = "Material path escapes the configured asset root.";
        return false;
    }

    std::error_code filesystem_error;
    const std::filesystem::path canonical_root =
        std::filesystem::weakly_canonical(
            asset_root, filesystem_error);
    if (filesystem_error) {
        error = "Unable to canonicalize the asset root.";
        return false;
    }

    std::filesystem::path component_path = canonical_root;
    for (const auto& component : relative_path.lexically_normal()) {
        if (component == ".") {
            continue;
        }
        component_path /= component;
        const auto status = std::filesystem::symlink_status(
            component_path, filesystem_error);
        if (filesystem_error) {
            error = "Unable to inspect the material path.";
            return false;
        }
        if (std::filesystem::is_symlink(status)) {
            error = "Symbolic links are not followed for material assets.";
            return false;
        }
    }

    absolute_path = std::filesystem::weakly_canonical(
        canonical_root / relative_path, filesystem_error);
    if (filesystem_error) {
        error = "Unable to canonicalize the material path.";
        return false;
    }
    const std::filesystem::path relative =
        std::filesystem::relative(
            absolute_path, canonical_root, filesystem_error);
    if (filesystem_error ||
        path_escapes_asset_root(relative) ||
        !std::filesystem::is_regular_file(
            absolute_path, filesystem_error) ||
        filesystem_error) {
        error = "Material asset is outside the root or inaccessible.";
        return false;
    }
    return true;
}

[[nodiscard]] bool read_material_factor(
    const nlohmann::json& value,
    const float minimum,
    const float maximum,
    float& output) {
    if (!value.is_number()) {
        return false;
    }
    const double decoded = value.get<double>();
    if (!std::isfinite(decoded) ||
        decoded < static_cast<double>(minimum) ||
        decoded > static_cast<double>(maximum)) {
        return false;
    }
    output = static_cast<float>(decoded);
    return true;
}

[[nodiscard]] bool load_material_document(
    const std::filesystem::path& asset_root,
    const std::filesystem::path& relative_path,
    MaterialEditorUiState& state,
    std::string& error) {
    std::filesystem::path absolute_path;
    if (!resolve_material_path(
            asset_root,
            relative_path,
            absolute_path,
            error)) {
        return false;
    }

    std::error_code filesystem_error;
    const std::uintmax_t file_size =
        std::filesystem::file_size(
            absolute_path, filesystem_error);
    if (filesystem_error || file_size == 0U ||
        file_size > maximum_material_file_bytes) {
        error =
            "Material file is empty or exceeds the 1 MiB safety limit.";
        return false;
    }
    std::ifstream input(absolute_path, std::ios::binary);
    if (!input) {
        error = "Unable to open the material asset.";
        return false;
    }

    try {
        nlohmann::json document =
            nlohmann::json::parse(input, nullptr, false);
        if (document.is_discarded() ||
            !document.is_object() ||
            document.value("schema", std::string{}) != "nane.asset" ||
            !document.contains("version") ||
            !document["version"].is_number_unsigned() ||
            document["version"].get<std::uint64_t>() != 1U ||
            document.value("kind", std::string{}) != "material" ||
            !document.contains("name") ||
            !document["name"].is_string() ||
            !document.contains("pbr") ||
            !document["pbr"].is_object()) {
            error = "Material schema, kind, or version is invalid.";
            return false;
        }
        const std::string& name =
            document["name"].get_ref<const std::string&>();
        if (name.size() >= state.name.size() ||
            name.find('\0') != std::string::npos) {
            error = "Material name exceeds 255 UTF-8 bytes.";
            return false;
        }
        const auto shoe_sound = document.value("shoe_contact_sound", std::string{});
        if (shoe_sound.size() >= state.shoe_contact_sound.size() || shoe_sound.find('\0') != std::string::npos) {
            error = "Invalid shoe contact audio path.";
            return false;
        }
        const nlohmann::json& pbr = document["pbr"];
        if (!pbr.contains("base_color") ||
            !pbr["base_color"].is_array() ||
            pbr["base_color"].size() != 4U ||
            !pbr.contains("metallic") ||
            !pbr.contains("roughness") ||
            !pbr.contains("ambient_occlusion")) {
            error = "Material PBR schema is invalid.";
            return false;
        }

        PbrMaterial material{};
        for (std::size_t channel = 0U; channel < 4U; ++channel) {
            if (!read_material_factor(
                    pbr["base_color"][channel],
                    0.0F,
                    1.0F,
                    material.base_color[
                        static_cast<glm::length_t>(channel)])) {
                error = "Material base color is invalid.";
                return false;
            }
        }
        if (!read_material_factor(
                pbr["metallic"],
                0.0F,
                1.0F,
                material.metallic) ||
            !read_material_factor(
                pbr["roughness"],
                minimum_pbr_roughness,
                1.0F,
                material.roughness) ||
            !read_material_factor(
                pbr["ambient_occlusion"],
                0.0F,
                1.0F,
                material.ambient_occlusion)) {
            error = "Material PBR factors are invalid.";
            return false;
        }
        if (pbr.contains("ior") &&
            !read_material_factor(
                pbr["ior"], 1.0F, std::numeric_limits<float>::max(), material.ior)) {
            error = "Material IOR must be finite and from 1 through FLT_MAX.";
            return false;
        }
        if (pbr.contains("model")) {
            if (!pbr["model"].is_string()) {
                error = "Material model must be standard, unlit or subsurface.";
                return false;
            }
            const auto model = parse_material_model(
                pbr["model"].get_ref<const std::string&>());
            if (!model || *model == MaterialModel::prototype_grid) {
                error = "Material model must be standard, unlit or subsurface.";
                return false;
            }
            material.model = *model;
        }
        if (pbr.contains("subsurface_profile")) {
            if (!pbr["subsurface_profile"].is_string()) {
                error = "Material subsurface profile must be none, narrow, medium, wide or foliage.";
                return false;
            }
            const auto profile = parse_subsurface_profile(
                pbr["subsurface_profile"].get_ref<const std::string&>());
            if (!profile) {
                error = "Material subsurface profile must be none, narrow, medium, wide or foliage.";
                return false;
            }
            material.subsurface_profile = *profile;
        }
        if (pbr.contains("subsurface_strength") && !read_material_factor(
                pbr["subsurface_strength"], 0.0F, 1.0F,
                material.subsurface_strength)) {
            error = "Material subsurface strength must be finite and from 0 through 1.";
            return false;
        }
        if (!document.contains("textures") ||
            !document["textures"].is_object()) {
            error = "Material texture references are invalid.";
            return false;
        }
        for (const auto& [semantic, reference] :
             document["textures"].items()) {
            constexpr std::array<std::string_view, 8U>
                supported_semantics{{
                    "base_color",
                    "normal",
                    "metallic",
                    "roughness",
                    "ambient_occlusion",
                    "emissive",
                    "metallic_roughness",
                    "displacement",
                }};
            if (std::ranges::find(
                    supported_semantics,
                    std::string_view(semantic)) ==
                supported_semantics.end()) {
                error =
                    "Material contains an unsupported texture semantic.";
                return false;
            }
            if (!reference.is_string()) {
                error =
                    "Material texture references must be strings.";
                return false;
            }
            const std::string& reference_text =
                reference.get_ref<const std::string&>();
            if (reference_text.empty() ||
                reference_text.size() > maximum_import_path_bytes ||
                reference_text.find('\0') != std::string::npos) {
                error =
                    "Material texture reference is empty or too long.";
                return false;
            }
            const std::filesystem::path texture_path =
                path_from_utf8(reference_text);
            if (path_escapes_asset_root(texture_path)) {
                error =
                    "Material texture reference escapes its asset.";
                return false;
            }
        }

        const bool has_displacement_texture =
            document["textures"].contains("displacement");
        MaterialTessellation tessellation{};
        if (document.contains("spom") || document.contains("tessellation")) {
            const auto settings = read_material_spom(document);
            if (!has_displacement_texture || !settings) {
                error = "SPOM requires a height map and valid material settings.";
                return false;
            }
            tessellation = *settings;
        }

        MaterialAlphaMode alpha_mode = MaterialAlphaMode::opaque;
        float alpha_cutoff = 0.5F;
        bool double_sided = false;
        bool glass = false;
        bool packed_ao = false;
        if (document.contains("alpha_mode")) {
            if (!document["alpha_mode"].is_string()) {
                error = "Material alpha_mode must be opaque, mask, or blend.";
                return false;
            }
            const std::string& mode_text =
                document["alpha_mode"].get_ref<const std::string&>();
            if (mode_text == "opaque") {
                alpha_mode = MaterialAlphaMode::opaque;
            } else if (mode_text == "mask") {
                alpha_mode = MaterialAlphaMode::mask;
            } else if (mode_text == "blend") {
                alpha_mode = MaterialAlphaMode::blend;
                double_sided = true;
            } else {
                error = "Material alpha_mode must be opaque, mask, or blend.";
                return false;
            }
        }
        if (document.contains("glass")) {
            if (!document["glass"].is_boolean()) {
                error = "Material glass must be boolean.";
                return false;
            }
            glass = document["glass"].get<bool>();
            if (glass) {
                alpha_mode = MaterialAlphaMode::blend;
                double_sided = true;
            }
        }
        if (document.contains("alpha_cutoff") &&
            !read_material_factor(
                document["alpha_cutoff"], 0.0F, 1.0F, alpha_cutoff)) {
            error = "Material alpha cutoff must be finite and from 0 through 1.";
            return false;
        }
        if (document.contains("double_sided")) {
            if (!document["double_sided"].is_boolean()) {
                error = "Material double_sided must be boolean.";
                return false;
            }
            double_sided = document["double_sided"].get<bool>();
        }
        if (document.contains("occlusion_in_metallic_roughness")) {
            if (!document["occlusion_in_metallic_roughness"].is_boolean()) {
                error = "Material occlusion_in_metallic_roughness must be boolean.";
                return false;
            }
            packed_ao = document["occlusion_in_metallic_roughness"].get<bool>();
        }

        state.shoe_contact_sound.fill('\0');
        std::memcpy(state.shoe_contact_sound.data(), shoe_sound.data(), shoe_sound.size());
        state.name.fill('\0');
        std::memcpy(state.name.data(), name.data(), name.size());
        state.document = std::move(document);
        state.relative_path = relative_path.lexically_normal();
        state.absolute_path = std::move(absolute_path);
        state.material = sanitize_pbr_material(material);
        state.tessellation = tessellation;
        state.alpha_mode = alpha_mode;
        state.alpha_cutoff = alpha_cutoff;
        state.double_sided = double_sided;
        state.glass = glass;
        state.packed_ao = packed_ao;
        state.has_displacement_texture = has_displacement_texture;
        state.loaded = true;
        state.dirty = false;
        state.error.clear();
        state.status =
            "Loaded " + path_to_utf8(state.relative_path);
        return true;
    } catch (const std::exception&) {
        error = "Material JSON contains an invalid value.";
        return false;
    }
}

enum class ExclusiveFileWriteResult : std::uint8_t {
    written,
    already_exists,
    failed,
};

class TemporaryMaterialPath final {
public:
    explicit TemporaryMaterialPath(
        std::filesystem::path path)
        : path_(std::move(path)) {}

    ~TemporaryMaterialPath() {
        if (!retain_) {
            std::error_code ignored;
            std::filesystem::remove(path_, ignored);
        }
    }

    TemporaryMaterialPath(const TemporaryMaterialPath&) = delete;
    TemporaryMaterialPath& operator=(
        const TemporaryMaterialPath&) = delete;

    void retain() noexcept {
        retain_ = true;
    }

private:
    std::filesystem::path path_{};
    bool retain_ = false;
};

#if defined(_WIN32)
class UniqueMaterialFile final {
public:
    explicit UniqueMaterialFile(const HANDLE handle) noexcept
        : handle_(handle) {}

    ~UniqueMaterialFile() {
        if (handle_ != INVALID_HANDLE_VALUE) {
            CloseHandle(handle_);
        }
    }

    UniqueMaterialFile(const UniqueMaterialFile&) = delete;
    UniqueMaterialFile& operator=(
        const UniqueMaterialFile&) = delete;

    [[nodiscard]] HANDLE get() const noexcept {
        return handle_;
    }

private:
    HANDLE handle_ = INVALID_HANDLE_VALUE;
};
#else
class UniqueMaterialFile final {
public:
    explicit UniqueMaterialFile(const int descriptor) noexcept
        : descriptor_(descriptor) {}

    ~UniqueMaterialFile() {
        if (descriptor_ >= 0) {
            static_cast<void>(::close(descriptor_));
        }
    }

    UniqueMaterialFile(const UniqueMaterialFile&) = delete;
    UniqueMaterialFile& operator=(
        const UniqueMaterialFile&) = delete;

    [[nodiscard]] int get() const noexcept {
        return descriptor_;
    }

private:
    int descriptor_ = -1;
};
#endif

[[nodiscard]] ExclusiveFileWriteResult
write_exclusive_material_file(
    const std::filesystem::path& path,
    const std::string_view contents,
    const std::filesystem::perms permissions,
    std::string& error) {
#if defined(_WIN32)
    static_cast<void>(permissions);
    const HANDLE raw_handle = CreateFileW(
        path.c_str(),
        GENERIC_WRITE,
        0U,
        nullptr,
        CREATE_NEW,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (raw_handle == INVALID_HANDLE_VALUE) {
        const DWORD code = GetLastError();
        if (code == ERROR_FILE_EXISTS ||
            code == ERROR_ALREADY_EXISTS) {
            return ExclusiveFileWriteResult::already_exists;
        }
        error =
            "Unable to create the temporary material file "
            "(Win32 error " +
            std::to_string(code) + ").";
        return ExclusiveFileWriteResult::failed;
    }
    UniqueMaterialFile file(raw_handle);
    std::size_t offset = 0U;
    while (offset < contents.size()) {
        const std::size_t remaining = contents.size() - offset;
        const DWORD chunk = static_cast<DWORD>(
            std::min<std::size_t>(
                remaining,
                static_cast<std::size_t>(
                    std::numeric_limits<DWORD>::max())));
        DWORD written = 0U;
        if (WriteFile(
                file.get(),
                contents.data() + offset,
                chunk,
                &written,
                nullptr) == 0 ||
            written == 0U) {
            error =
                "Unable to write the complete temporary material file.";
            return ExclusiveFileWriteResult::failed;
        }
        offset += static_cast<std::size_t>(written);
    }
    if (FlushFileBuffers(file.get()) == 0) {
        error = "Unable to flush the temporary material file.";
        return ExclusiveFileWriteResult::failed;
    }
#else
    const int descriptor = ::open(
        path.c_str(),
        O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC,
        0600);
    if (descriptor < 0) {
        if (errno == EEXIST) {
            return ExclusiveFileWriteResult::already_exists;
        }
        error =
            "Unable to create the temporary material file "
            "(errno " +
            std::to_string(errno) + ").";
        return ExclusiveFileWriteResult::failed;
    }
    UniqueMaterialFile file(descriptor);
    const mode_t native_permissions =
        static_cast<mode_t>(permissions) &
        static_cast<mode_t>(0777);
    if (::fchmod(file.get(), native_permissions) != 0) {
        error = "Unable to preserve material file permissions.";
        return ExclusiveFileWriteResult::failed;
    }
    std::size_t offset = 0U;
    while (offset < contents.size()) {
        const ssize_t written = ::write(
            file.get(),
            contents.data() + offset,
            contents.size() - offset);
        if (written < 0 && errno == EINTR) {
            continue;
        }
        if (written <= 0) {
            error =
                "Unable to write the complete temporary material file.";
            return ExclusiveFileWriteResult::failed;
        }
        offset += static_cast<std::size_t>(written);
    }
    if (::fsync(file.get()) != 0) {
        error = "Unable to flush the temporary material file.";
        return ExclusiveFileWriteResult::failed;
    }
#endif
    return ExclusiveFileWriteResult::written;
}

[[nodiscard]] bool replace_material_file(
    const std::filesystem::path& temporary,
    const std::filesystem::path& destination,
    std::string& error) {
#if defined(_WIN32)
    if (MoveFileExW(
            temporary.c_str(),
            destination.c_str(),
            MOVEFILE_REPLACE_EXISTING |
                MOVEFILE_WRITE_THROUGH) == 0) {
        error =
            "Unable to replace the material file (Win32 error " +
            std::to_string(GetLastError()) +
            "). The complete temporary file was retained.";
        return false;
    }
    return true;
#else
    std::error_code filesystem_error;
    std::filesystem::rename(
        temporary, destination, filesystem_error);
    if (filesystem_error) {
        error =
            "Unable to replace the material file. The complete "
            "temporary file was retained.";
        return false;
    }
    return true;
#endif
}

[[nodiscard]] bool save_material_document(
    MaterialEditorUiState& state,
    const std::filesystem::path& asset_root,
    std::string& error) {
    error.clear();
    if (!state.loaded || state.absolute_path.empty()) {
        error = "No material is loaded.";
        return false;
    }
    const bool supports_relief = state.material.model != MaterialModel::gpu_grass &&
        !state.document.contains("grass_wind") && !state.document.contains("tidal_surface") &&
        !state.document.contains("landscape") &&
        !(state.document.contains("stream_water") && state.document["stream_water"] == true);
    if (state.tessellation.enabled() && (!supports_relief || state.alpha_mode == MaterialAlphaMode::mask)) {
        error = "This material type does not support SPOM.";
        return false;
    }
    if (state.document.contains("landscape") &&
        (state.material.model != MaterialModel::standard || state.alpha_mode != MaterialAlphaMode::opaque ||
         state.glass || state.tessellation.enabled())) {
        error = "Landscape detail requires an opaque standard material.";
        return false;
    }
    std::filesystem::path revalidated_path;
    if (!resolve_material_path(
            asset_root,
            state.relative_path,
            revalidated_path,
            error) ||
        revalidated_path != state.absolute_path) {
        if (error.empty()) {
            error =
                "Material path changed after it was opened.";
        }
        return false;
    }
    std::error_code filesystem_error;
    const std::filesystem::perms material_permissions =
        std::filesystem::status(
            state.absolute_path, filesystem_error).permissions();
    if (filesystem_error ||
        material_permissions == std::filesystem::perms::unknown) {
        error = "Unable to read the material file permissions.";
        return false;
    }
    const std::string_view name(state.name.data());
    if (name.empty()) {
        error = "Material name cannot be empty.";
        return false;
    }

    try {
        const PbrMaterial material =
            sanitize_pbr_material(state.material);
        const auto readable_float = [](const float value) {
            constexpr double precision = 1'000'000.0;
            return std::round(static_cast<double>(value) * precision) /
                precision;
        };
        const std::string_view shoe_sound(state.shoe_contact_sound.data());
        if (shoe_sound.empty()) {
            state.document.erase("shoe_contact_sound");
        } else if (shoe_sound.ends_with(".nanecue.json")) {
            SoundCueAsset cue;
            if (!load_sound_cue_file(asset_root, shoe_sound, cue, error)) return false;
            state.document["shoe_contact_sound"] = shoe_sound;
        } else {
            std::filesystem::path resolved, relative;
            std::string display_name;
            bool stream = false;
            if (!resolve_sandboxed_audio_file(asset_root, shoe_sound, resolved, relative, display_name, stream, error)) return false;
            state.document["shoe_contact_sound"] = shoe_sound;
        }
        state.document["name"] = std::string(name);
        state.document["alpha_mode"] = std::string(to_token(state.alpha_mode));
        state.document["alpha_cutoff"] = readable_float(
            std::clamp(state.alpha_cutoff, 0.0F, 1.0F));
        state.document["double_sided"] = state.double_sided;
        if (state.glass) {
            state.document["glass"] = true;
        } else {
            state.document.erase("glass");
        }
        if (state.packed_ao) {
            state.document["occlusion_in_metallic_roughness"] = true;
        } else {
            state.document.erase("occlusion_in_metallic_roughness");
        }
        state.document["pbr"] = {
            {"base_color",
             {material.base_color.x,
              material.base_color.y,
              material.base_color.z,
              material.base_color.w}},
            {"metallic", material.metallic},
            {"roughness", material.roughness},
            {"ambient_occlusion", material.ambient_occlusion},
            {"ior", material.ior},
            {"model", to_token(material.model)},
            {"subsurface_profile", to_token(material.subsurface_profile)},
            {"subsurface_strength", material.subsurface_strength},
        };
        if (state.has_displacement_texture && supports_relief) {
            const bool legacy = state.document.contains("tessellation");
            auto& relief = state.document[legacy ? "tessellation" : "spom"];
            relief = {
                {"enabled", state.tessellation.enabled_flag != 0U},
                {"displacement_scale", readable_float(
                    state.tessellation.displacement_scale)},
                {"displacement_center", readable_float(
                    state.tessellation.displacement_center)},
                {"max_steps", state.tessellation.max_steps},
                {"up_facing_only", state.tessellation.up_facing_only != 0U},
                {"normal_threshold", readable_float(
                    state.tessellation.normal_threshold)},
                {"uv_edge_fade", readable_float(
                    state.tessellation.uv_edge_fade)},
            };
            if (legacy) {
                relief["target_edge_pixels"] = readable_float(state.tessellation.target_edge_pixels);
                relief["maximum_factor"] = readable_float(state.tessellation.maximum_factor);
            }
        } else {
            state.document.erase("spom");
            state.document.erase("tessellation");
        }
        const std::string serialized =
            state.document.dump(2) + '\n';
        if (serialized.size() > maximum_material_file_bytes) {
            error =
                "Serialized material exceeds the 1 MiB safety limit.";
            return false;
        }

        std::filesystem::path temporary;
        const auto unique_value =
            std::chrono::steady_clock::now()
                .time_since_epoch()
                .count();
        for (std::uint32_t attempt = 0U;
             attempt < 32U;
             ++attempt) {
            temporary = state.absolute_path;
            temporary +=
                ".tmp." + std::to_string(unique_value) +
                "." + std::to_string(attempt);
            const ExclusiveFileWriteResult written =
                write_exclusive_material_file(
                    temporary,
                    serialized,
                    material_permissions,
                    error);
            if (written == ExclusiveFileWriteResult::written) {
                break;
            }
            if (written == ExclusiveFileWriteResult::failed) {
                std::error_code ignored;
                std::filesystem::remove(temporary, ignored);
                return false;
            }
            temporary.clear();
        }
        if (temporary.empty()) {
            error =
                "Unable to reserve a unique temporary material path.";
            return false;
        }
        TemporaryMaterialPath temporary_lifetime(temporary);
        if (!replace_material_file(
                temporary, state.absolute_path, error)) {
            temporary_lifetime.retain();
            return false;
        }
        state.material = material;
        state.dirty = false;
        state.error.clear();
        state.status =
            "Saved " + path_to_utf8(state.relative_path);
        return true;
    } catch (const std::exception&) {
        error = "Unable to encode the material as valid JSON.";
        return false;
    }
}

[[nodiscard]] bool point_inside_asset_drop_region(
    const SDL_DropEvent& event,
    const ExternalAssetDropState& state) {
    if (!state.region_valid ||
        event.windowID != state.window_id) {
        return false;
    }
    SDL_Window* const dropped_window =
        SDL_GetWindowFromID(event.windowID);
    if (dropped_window == nullptr) {
        return false;
    }
    const bool global_coordinates =
        (ImGui::GetIO().ConfigFlags &
         ImGuiConfigFlags_ViewportsEnable) != 0;
    int window_x = 0;
    int window_y = 0;
    if (global_coordinates &&
        !SDL_GetWindowPosition(
            dropped_window, &window_x, &window_y)) {
        return false;
    }
    const ImVec2 point{
        event.x +
            (global_coordinates
                ? static_cast<float>(window_x)
                : 0.0F),
        event.y +
            (global_coordinates
                ? static_cast<float>(window_y)
                : 0.0F),
    };
    return point.x >= state.minimum.x &&
        point.x <= state.maximum.x &&
        point.y >= state.minimum.y &&
        point.y <= state.maximum.y;
}

[[nodiscard]] SDL_Window* viewport_sdl_window(
    const ImGuiViewport* const viewport) noexcept {
    if (viewport == nullptr || viewport->PlatformHandle == nullptr) {
        return nullptr;
    }
    const auto encoded = reinterpret_cast<std::uintptr_t>(
        viewport->PlatformHandle);
    if (encoded <=
        static_cast<std::uintptr_t>(
            std::numeric_limits<SDL_WindowID>::max())) {
        if (SDL_Window* const by_id =
                SDL_GetWindowFromID(
                    static_cast<SDL_WindowID>(encoded))) {
            return by_id;
        }
    }
    return static_cast<SDL_Window*>(viewport->PlatformHandle);
}

void draw_node_uuid_binder(
    const char* const id_suffix,
    const char* const label,
    SceneUuid& uuid_field,
    const SceneDocument& scene,
    const SceneNodeId selected_node,
    bool& modified) {
    ImGui::PushID(id_suffix);
    std::string desc = "(none)";
    if (uuid_field) {
        const SceneNodeId bound = scene.find_by_uuid(uuid_field);
        if (const auto nr = scene.node(bound)) {
            desc = nr->get().name + " [" +
                format_scene_uuid(uuid_field).substr(0U, 8U) + "]";
        } else {
            desc = format_scene_uuid(uuid_field);
        }
    }
    ImGui::Text("%s: %s", label, desc.c_str());
    ImGui::SameLine();
    if (ImGui::SmallButton("Bind Selected") && scene.valid(selected_node)) {
        if (const auto u = scene.uuid(selected_node)) {
            uuid_field = *u;
            modified = true;
        }
    }
    if (uuid_field) {
        ImGui::SameLine();
        if (ImGui::SmallButton("Clear")) {
            uuid_field = {};
            modified = true;
        }
    }
    ImGui::PopID();
}

} // namespace

EditorUi::EditorUi() = default;

void EditorUi::start_agent_host() {
    if (!agents_) agents_ = std::make_unique<EditorAgents>();
}
void EditorUi::tick_agents(SceneDocument& scene) {
    if (agents_) agents_->tick(scene, *this);
}
bool EditorUi::agent_reserved(const SceneDocument& scene, SceneNodeId id, bool subtree) const noexcept {
    return agents_ && agents_->owner(scene, id, subtree);
}
bool EditorUi::agent_edit_in_progress() const noexcept {
    return inspector_edit_snapshot_.has_value() || gizmo_edit_snapshot_.has_value() ||
           ImGui::IsAnyItemActive() || ImGuizmo::IsUsing();
}
bool EditorUi::selection_reserved(const SceneDocument& scene, bool subtree) const {
    if (!agents_ || !agents_->claimed()) return false;
    if (agents_->owner(scene, selected_node_, subtree)) return true;
    return group_anchor_ == selected_node_ && std::ranges::any_of(additional_selection_,
        [&](SceneNodeId id) { return agents_->owner(scene, id, subtree) != nullptr; });
}
bool EditorUi::agent_scope_busy(const SceneDocument& scene, SceneNodeId root, bool subtree) const {
    if (!agent_edit_in_progress()) return false;
    const auto ancestor = [&](SceneNodeId node, SceneNodeId target) {
        for (; node; node = scene.parent(node)) if (node == target) return true;
        return false;
    };
    const auto overlaps = [&](SceneNodeId selected) {
        return ancestor(root, selected) || (subtree && ancestor(selected, root));
    };
    return overlaps(selected_node_) || (group_anchor_ == selected_node_ &&
        std::ranges::any_of(additional_selection_, overlaps));
}
bool EditorUi::agent_selection_valid(const SceneDocument& document) const noexcept {
    if (selected_node_ && !document.valid(selected_node_)) return false;
    return group_anchor_ != selected_node_ || std::ranges::all_of(additional_selection_,
        [&](SceneNodeId id) { return document.valid(id); });
}
void EditorUi::checkpoint_discrete_edit(const SceneDocument& scene) {
    // Finish pending continuous edits so undo can revert this action separately.
    for (auto* snapshot : {&inspector_edit_snapshot_, &gizmo_edit_snapshot_}) {
        if (*snapshot) {
            push_undo_snapshot(std::move(**snapshot));
            snapshot->reset();
        }
    }
    checkpoint_scene(scene);
}

EditorUi::~EditorUi() noexcept {
    shutdown();
}

void EditorUi::initialize(
    SDL_Window* const main_window,
    Renderer& renderer,
    AudioEngine* const audio_engine,
    InputActionSystem* const input_actions,
    const std::string_view explicit_project_path,
    GameplaySession* const gameplay_session,
    AnimatorRuntimeSystem* const edit_animator_preview) {
    if (renderer_ != nullptr || main_window == nullptr) {
        fatal("Editor UI was initialized with invalid state.");
    }
    renderer_ = &renderer;
    main_window_ = main_window;
    audio_engine_ = audio_engine;
    input_actions_ = input_actions;
    gameplay_session_ = gameplay_session;
    edit_animator_preview_ = edit_animator_preview;
    ui_loc_status_.clear();
    save_slot_path_buf_.fill('\0');
    constexpr std::string_view default_save_slot =
        "saves/quicksave.nanesave.json";
    std::memcpy(
        save_slot_path_buf_.data(),
        default_save_slot.data(),
        default_save_slot.size());
    pending_quick_save_path_.reset();
    pending_quick_load_path_.reset();
    save_load_status_.clear();
    save_load_error_.clear();
    skeleton_wireframe_scratch_.clear();
    import_worker_ = std::make_unique<AssetImportWorker>();
    import_ui_ = std::make_unique<AssetImportUiState>();
    external_drop_ = std::make_unique<ExternalAssetDropState>();
    material_editor_ =
        std::make_unique<MaterialEditorUiState>();
    audio_input_ui_ =
        std::make_unique<AudioInputUiState>();
    sequencer_ui_ =
        std::make_unique<SequencerEditorUiState>();
    navigation_ui_ =
        std::make_unique<NavigationEditorUiState>();
    constexpr std::string_view default_scatter_name{"Plant"};
    std::memcpy(
        scatter_name_prefix_.data(),
        default_scatter_name.data(),
        default_scatter_name.size());
    undo_history_.reserve(maximum_history_entries);
    redo_history_.reserve(maximum_history_entries);
    scatter_created_.reserve(maximum_scatter_instances);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    io.ConfigFlags |= ImGuiConfigFlags_DockingEnable;
    io.ConfigDpiScaleFonts = true;
    io.ConfigDpiScaleViewports = true;

    const bool platform_is_supported =
#if defined(_WIN32)
        true;
#else
        [] {
            const char* const video_driver =
                SDL_GetCurrentVideoDriver();
            return video_driver != nullptr &&
                std::string_view(video_driver) == "x11";
        }();
#endif
    platform_windows_enabled_ =
        platform_is_supported &&
        gui_.supports_platform_viewports(renderer);
    if (platform_windows_enabled_) {
        io.ConfigFlags |= ImGuiConfigFlags_ViewportsEnable;
    }
    ui_kit_.initialize(16.F);
#ifdef NANE_UI_KIT_DESKTOP
    ui_kit_.use_desktop_style();
#endif
    auto& gizmo = ImGuizmo::GetStyle();
    gizmo.TranslationLineThickness = 2.F;
    gizmo.TranslationLineArrowSize = 6.F;
    gizmo.ScaleLineThickness = 2.F;
    gizmo.RotationLineThickness = 2.F;
    gizmo.RotationOuterLineThickness = 1.5F;
    gizmo.CenterCircleSize = 4.F;
    gizmo.Colors[ImGuizmo::DIRECTION_X] = {.88F, .07F, .045F, 1.F};
    gizmo.Colors[ImGuizmo::DIRECTION_Y] = {.29F, .69F, .075F, 1.F};
    gizmo.Colors[ImGuizmo::DIRECTION_Z] = {.07F, .31F, .96F, 1.F};
    ImGuizmo::SetGizmoSizeClipSpace(.12F);
    ImGuizmo::AllowAxisFlip(false);

    if (!RenderGui::initialize_platform(main_window)) {
        fatal("Unable to initialize Dear ImGui SDL3 backend.");
    }
    initialize_render_gui(renderer);
    register_scene_texture(renderer);

    hierarchy_rows_.reserve(max_scene_nodes);
    if (const auto asset_root =
            find_runtime_asset_root(explicit_project_path)) {
        project_root_ = asset_root->project_root;
        project_name_ = asset_root->project_name;
#ifdef _WIN32
        if (asset_root->project_owned)
            plugin_context = {project_root_, executable_directory().value_or(std::filesystem::path{})};
#endif
        if (asset_browser_.initialize(
                asset_root->path, asset_error_)) {
            asset_import_enabled_ =
                asset_root->project_owned;
            scene_path_ =
                asset_browser_.root() /
                asset_root->startup_scene_relative_path;
            scene_file_name_ =
                scene_path_.filename().string();
            scene_file_status_ =
                "Game scene; Save updates assets/" +
                asset_root->startup_scene_relative_path;
            if (!asset_import_enabled_) {
                asset_error_ =
                    "Packaged assets are browse-only. Open the editor "
                    "from a project checkout to import assets.";
            }
        }
    } else {
        asset_error_ =
            "Unable to locate a project or packaged assets directory.";
    }
}

void EditorUi::toggle_wireframe(Renderer& renderer) {
    if (renderer.set_wireframe(!renderer.wireframe()))
        workspace_.wireframe = renderer.wireframe();
}

void EditorUi::load_workspace(bool restore_placement, bool automation) {
    // Keep automated sessions in their working directory. Interactive launches
    // from the launcher and --project must resolve the same project layout.
    if (!automation && !project_root_.empty()) {
        workspace_filename_ = path_to_utf8(project_root_ / "imgui.ini");
        ImGui::GetIO().IniFilename = workspace_filename_.c_str();
    }
    workspace_ = {};
    workspace_.register_settings();
    ImGui::LoadIniSettingsFromDisk(ImGui::GetIO().IniFilename);
    previous_workspace_ = workspace_;
    ui_kit_.set_compact(workspace_.compact_ui);
    track_window_ = restore_placement;
    if (track_window_) {
        workspace_.restore_window(main_window_);
        workspace_.remember_window(main_window_);
    }
#ifdef NANE_EDITOR_WHITEBOX
    white_box_.open = workspace_.panels.white_box;
#endif
    if (workspace_.wireframe && !renderer_->wireframe())
        static_cast<void>(renderer_->set_wireframe(true));
    set_weather_preview(workspace_.weather_preview && renderer_->weather().available(), *renderer_);
}

void EditorUi::shutdown() noexcept {
#ifdef _WIN32
    plugin_panel.shutdown();
#endif
    agents_.reset();
    if (renderer_ == nullptr) {
        return;
    }
    if (import_worker_) {
        import_worker_->stop();
    }
    static_cast<void>(renderer_->wait_idle());
    unregister_scene_texture();
#ifdef NANE_TEAM_UI
    team_ui.shutdown();
#endif
    shutdown_render_gui();
    ui_kit_.shutdown();
    if (ImGui::GetCurrentContext() != nullptr) {
        if (ImGui::GetIO().BackendPlatformUserData != nullptr) {
            ImGui_ImplSDL3_Shutdown();
        }
        ImGui::DestroyContext();
    }
    renderer_ = nullptr;
    main_window_ = nullptr;
    audio_engine_ = nullptr;
    input_actions_ = nullptr;
    gameplay_session_ = nullptr;
    edit_animator_preview_ = nullptr;
    pending_quick_save_path_.reset();
    pending_quick_load_path_.reset();
    save_load_status_.clear();
    save_load_error_.clear();
    skeleton_wireframe_scratch_.clear();
    known_viewport_generation_ = 0U;
    known_swapchain_generation_ = 0U;
    platform_windows_enabled_ = false;
    default_layout_initialized_ = false;
    reset_layout_requested_ = false;
    wants_quit_ = false;
    quit_requested_ = false;
    quit_confirmation_requested_ = false;
    save_requested_ = false;
    open_requested_ = false;
    open_confirmation_requested_ = false;
    import_dialog_requested_ = false;
    scene_replaced_ = false;
    startup_camera_requested_ = false;
    saved_material_update_.reset();
    saved_content_revision_ = 0U;
    saved_structure_revision_ = 0U;
    selected_asset_.reset();
    sequencer_ui_.reset();
    navigation_ui_.reset();
    audio_input_ui_.reset();
    material_editor_.reset();
    external_drop_.reset();
    import_ui_.reset();
    import_worker_.reset();
    asset_import_enabled_ = false;
    history_baseline_.reset();
    undo_history_.clear();
    redo_history_.clear();
    additional_selection_.clear();
    group_anchor_ = {};
    selected_node_ = {};
    pending_delete_ = {};
    pending_duplicate_ = {};
    delete_confirmation_ = {};
    pending_reparent_child_ = {};
    pending_reparent_parent_ = {};
    edit_scene_snapshot_.reset();
    inspector_edit_snapshot_.reset();
    gizmo_edit_snapshot_.reset();
    focus_selection_requested_ = false;
    scatter_created_.clear();
    project_root_.clear();
    project_name_.clear();
    pending_open_scene_path_.clear();
}

bool EditorUi::set_scene_fullscreen(const bool enabled) {
    if (enabled == ((SDL_GetWindowFlags(main_window_) & SDL_WINDOW_FULLSCREEN) != 0)) return true;
    if (ImGui::GetTopMostPopupModal()) return SDL_SetError("Close the editor modal before changing fullscreen mode");
    if (!SDL_SetWindowFullscreen(main_window_, enabled)) return false;
    if (game_mouse_window_id_ != 0U) {
        set_game_mouse_capture(nullptr);
        game_mouse_capture_requested_ = true;
    }
    return true;
}

void EditorUi::process_event(const SDL_Event& event) {
    if (renderer_ != nullptr) {
        if (track_window_ && (event.type == SDL_EVENT_WINDOW_MOVED ||
                event.type == SDL_EVENT_WINDOW_RESIZED || event.type == SDL_EVENT_WINDOW_MAXIMIZED ||
                event.type == SDL_EVENT_WINDOW_RESTORED) && event.window.windowID == SDL_GetWindowID(main_window_))
            workspace_.remember_window(main_window_);
        if (audio_input_ui_ != nullptr &&
            workspace_.panels.audio_input &&
            audio_input_ui_->capturing_action.has_value() &&
            input_actions_ != nullptr) {
            const InputAction action = *audio_input_ui_->capturing_action;
            ActionBinding edited = input_actions_->binding(action);
            if (event.type == SDL_EVENT_KEY_DOWN && !event.key.repeat) {
                if (event.key.key == SDLK_ESCAPE) {
                    audio_input_ui_->capturing_action.reset();
                    audio_input_ui_->capture_mode =
                        AudioInputUiState::CaptureMode::none;
                    audio_input_ui_->status = "Cancelled rebind.";
                    return;
                }
                if (event.key.key == SDLK_BACKSPACE ||
                    event.key.key == SDLK_DELETE) {
                    if (audio_input_ui_->capture_mode ==
                        AudioInputUiState::CaptureMode::primary_key) {
                        edited.primary_key = InputKey::none;
                    } else if (audio_input_ui_->capture_mode ==
                               AudioInputUiState::CaptureMode::secondary_key) {
                        edited.secondary_key = InputKey::none;
                    } else if (audio_input_ui_->capture_mode ==
                               AudioInputUiState::CaptureMode::gamepad_button) {
                        edited.gamepad_button = GamepadButton::none;
                    }
                    input_actions_->set_binding(action, edited);
                    audio_input_ui_->capturing_action.reset();
                    audio_input_ui_->capture_mode =
                        AudioInputUiState::CaptureMode::none;
                    audio_input_ui_->status =
                        "Cleared binding for " +
                        std::string(input_action_display_name(action)) + ".";
                    return;
                }
                if (audio_input_ui_->capture_mode ==
                        AudioInputUiState::CaptureMode::primary_key ||
                    audio_input_ui_->capture_mode ==
                        AudioInputUiState::CaptureMode::secondary_key) {
                    const InputKey mapped =
                        input_key_from_sdl_keycode(event.key.key);
                    if (mapped != InputKey::none) {
                        if (audio_input_ui_->capture_mode ==
                            AudioInputUiState::CaptureMode::primary_key) {
                            edited.primary_key = mapped;
                        } else {
                            edited.secondary_key = mapped;
                        }
                        input_actions_->set_binding(action, edited);
                        audio_input_ui_->capturing_action.reset();
                        audio_input_ui_->capture_mode =
                            AudioInputUiState::CaptureMode::none;
                        audio_input_ui_->status =
                            "Bound " +
                            std::string(input_action_display_name(action)) +
                            " to " + std::string(to_token(mapped)) + ".";
                        return;
                    }
                }
            } else if (event.type == SDL_EVENT_MOUSE_BUTTON_DOWN &&
                       (audio_input_ui_->capture_mode ==
                            AudioInputUiState::CaptureMode::primary_key ||
                        audio_input_ui_->capture_mode ==
                            AudioInputUiState::CaptureMode::secondary_key)) {
                const InputKey mapped =
                    input_key_from_sdl_mouse_button(event.button.button);
                if (mapped != InputKey::none) {
                    if (audio_input_ui_->capture_mode ==
                        AudioInputUiState::CaptureMode::primary_key) {
                        edited.primary_key = mapped;
                    } else {
                        edited.secondary_key = mapped;
                    }
                    input_actions_->set_binding(action, edited);
                    audio_input_ui_->capturing_action.reset();
                    audio_input_ui_->capture_mode =
                        AudioInputUiState::CaptureMode::none;
                    audio_input_ui_->status =
                        "Bound " +
                        std::string(input_action_display_name(action)) +
                        " to " + std::string(to_token(mapped)) + ".";
                    return;
                }
            }
        }
        constexpr SDL_Keymod shortcut_modifiers = SDL_KMOD_CTRL | SDL_KMOD_SHIFT | SDL_KMOD_ALT | SDL_KMOD_GUI;
        if (event.type == SDL_EVENT_KEY_DOWN && !event.key.repeat &&
            (event.key.mod & shortcut_modifiers) == 0) {
            if (event.key.key == SDLK_F9) {
                workspace_.viewport_stats = !workspace_.viewport_stats;
                return;
            }
            if (event.key.key == SDLK_F11 && ImGui::GetTopMostPopupModal() == nullptr) {
                const bool enter = !(SDL_GetWindowFlags(main_window_) & SDL_WINDOW_FULLSCREEN);
                if (!set_scene_fullscreen(enter)) {
                    std::fprintf(stderr, "Unable to toggle fullscreen Scene View: %s\n", SDL_GetError());
                }
                return;
            }
        }
        const bool ui_wants_cursor =
            gameplay_session_ != nullptr &&
            gameplay_session_->active() &&
            gameplay_session_->game_ui().wants_mouse_cursor();
        const bool ui_handles_esc =
            gameplay_session_ != nullptr &&
            gameplay_session_->active() &&
            gameplay_session_->game_ui().handles_escape_key();
        if (play_state_ == EditorPlayState::edit && event.type == SDL_EVENT_MOUSE_MOTION &&
            (event.motion.state & SDL_BUTTON_RMASK) && scene_window_ &&
            SDL_GetWindowFromID(event.motion.windowID) == viewport_sdl_window(ImGui::FindViewportByID(scene_window_))) {
            pending_mouse_delta_x_ += event.motion.xrel;
            pending_mouse_delta_y_ += event.motion.yrel;
        }
        if (game_mouse_window_id_ != 0U) {
            if ((event.type == SDL_EVENT_WINDOW_FOCUS_LOST ||
                 event.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED) &&
                event.window.windowID == game_mouse_window_id_) {
                set_game_mouse_capture(nullptr);
            } else if (event.type == SDL_EVENT_KEY_DOWN && !event.key.repeat &&
                       event.key.key == SDLK_ESCAPE) {
                set_game_mouse_capture(nullptr);
                if (ui_handles_esc &&
                    play_state_ == EditorPlayState::playing &&
                    input_actions_ != nullptr) {
                    input_actions_->set_key_down(InputKey::escape, true);
                }
                return;
            } else if (event.type == SDL_EVENT_MOUSE_MOTION &&
                       event.motion.windowID == game_mouse_window_id_) {
                pending_mouse_delta_x_ += event.motion.xrel;
                pending_mouse_delta_y_ += event.motion.yrel;
                if (play_state_ == EditorPlayState::playing &&
                    input_actions_ != nullptr) {
                    input_actions_->add_mouse_delta(
                        event.motion.xrel, event.motion.yrel);
                }
            }
        }
        const bool allow_unfocused_ui_input =
            ui_wants_cursor &&
            (ImGui::GetCurrentContext() == nullptr ||
             !ImGui::GetIO().WantTextInput);
        // A press may release capture before its matching key-up arrives.
        const bool releasing_input = event.type == SDL_EVENT_KEY_UP ||
            event.type == SDL_EVENT_MOUSE_BUTTON_UP;
        if ((game_mouse_window_id_ != 0U || allow_unfocused_ui_input || releasing_input) &&
            play_state_ == EditorPlayState::playing &&
            input_actions_ != nullptr) {
            if ((event.type == SDL_EVENT_KEY_DOWN ||
                 event.type == SDL_EVENT_KEY_UP) &&
                !event.key.repeat) {
                const InputKey mapped =
                    input_key_from_sdl_keycode(event.key.key);
                if (mapped != InputKey::none) {
                    input_actions_->set_key_down(
                        mapped, event.type == SDL_EVENT_KEY_DOWN);
                }
            } else if (event.type == SDL_EVENT_MOUSE_BUTTON_DOWN ||
                       event.type == SDL_EVENT_MOUSE_BUTTON_UP) {
                const InputKey mapped =
                    input_key_from_sdl_mouse_button(event.button.button);
                if (mapped != InputKey::none) {
                    input_actions_->set_key_down(
                        mapped,
                        event.type == SDL_EVENT_MOUSE_BUTTON_DOWN);
                }
            }
        }
        static_cast<void>(ImGui_ImplSDL3_ProcessEvent(&event));
        if (event.type == SDL_EVENT_KEY_DOWN &&
            !event.key.repeat) {
            if (event.key.key == SDLK_F5 &&
                (play_state_ == EditorPlayState::edit ||
                 (event.key.mod & SDL_KMOD_SHIFT) != 0)) {
                toggle_play_requested_ = true;
            } else if (event.key.key == SDLK_F6) {
                toggle_external_window_requested_ = true;
            }
        }
        if (external_drop_ != nullptr &&
            (event.type == SDL_EVENT_DROP_BEGIN ||
             event.type == SDL_EVENT_DROP_POSITION ||
             event.type == SDL_EVENT_DROP_FILE ||
             event.type == SDL_EVENT_DROP_COMPLETE)) {
            if (play_state_ != EditorPlayState::edit ||
                !asset_import_enabled_) {
                external_drop_->sources.clear();
                external_drop_->batch_active = false;
                external_drop_->hover = false;
                asset_error_ =
                    !asset_import_enabled_
                    ? "Packaged assets are browse-only; import requires "
                      "a project checkout."
                    : "Asset import is available only in Edit mode.";
                return;
            }
            if (event.type == SDL_EVENT_DROP_BEGIN) {
                external_drop_->sources.clear();
                external_drop_->batch_active = true;
                external_drop_->hover = false;
                return;
            }
            if (event.type == SDL_EVENT_DROP_POSITION) {
                external_drop_->hover =
                    point_inside_asset_drop_region(
                        event.drop, *external_drop_);
                return;
            }
            if (event.type == SDL_EVENT_DROP_FILE) {
                if (!external_drop_->batch_active) {
                    external_drop_->sources.clear();
                    external_drop_->batch_active = true;
                }
                external_drop_->hover =
                    point_inside_asset_drop_region(
                        event.drop, *external_drop_);
                if (!external_drop_->hover ||
                    event.drop.data == nullptr) {
                    return;
                }
                if (external_drop_->sources.size() >=
                    maximum_import_sources) {
                    asset_error_ =
                        "A dropped import batch is limited to 128 files.";
                    return;
                }
                const std::string_view path_text(event.drop.data);
                if (path_text.empty() ||
                    path_text.size() >
                        maximum_import_path_bytes) {
                    asset_error_ =
                        "A dropped asset path is empty or too long.";
                    return;
                }
                external_drop_->sources.push_back(
                    path_from_utf8(path_text));
                return;
            }
            if (event.type == SDL_EVENT_DROP_COMPLETE) {
                external_drop_->batch_active = false;
                external_drop_->hover = false;
                if (!external_drop_->sources.empty()) {
                    queue_import_sources(
                        std::move(external_drop_->sources));
                    external_drop_->sources.clear();
                }
            }
        }
    }
}

void EditorUi::synchronize_renderer(Renderer& renderer) {
    if (renderer_ == nullptr) {
        return;
    }
    if (known_swapchain_generation_ !=
        renderer.swapchain_generation()) {
        // Renderer swapchain recreation already establishes device idle
        // before retiring backend-visible formats and image descriptors.
        if (gui_.requires_restart(renderer)) {
            // The Vulkan multi-viewport shutdown destroys platform viewport
            // data as well, so both backends must be restarted together.
            unregister_scene_texture();
            shutdown_render_gui();
            ImGui_ImplSDL3_Shutdown();
            if (!RenderGui::initialize_platform(main_window_)) {
                fatal(
                    "Unable to restart Dear ImGui SDL3 backend.");
            }
            initialize_render_gui(renderer);
            register_scene_texture(renderer);
            return;
        }
        known_swapchain_generation_ =
            renderer.swapchain_generation();
    }
    if (known_viewport_generation_ !=
        renderer.editor_viewport_generation()) {
        // prepare_editor_viewport() waited before replacing the sampled image.
        unregister_scene_texture();
        register_scene_texture(renderer);
    }
}

void EditorUi::prune_selection(SceneDocument& scene) {
    if (group_anchor_ != selected_node_) additional_selection_.clear();
    std::erase_if(additional_selection_, [&](SceneNodeId id) { return !scene.valid(id); });
    if (scene.valid(selected_node_)) return;
    if (additional_selection_.empty()) {
        static_cast<void>(select_node(scene, {}));
        return;
    }
    selected_node_ = additional_selection_.back();
    additional_selection_.pop_back();
    group_anchor_ = selected_node_;
    placement_pick_ = {};
    name_buffer_node_ = {};
    inspector_edit_snapshot_.reset();
    gizmo_edit_snapshot_.reset();
}

void EditorUi::update_selection_highlight(const SceneDocument& scene, Renderer& renderer) const {
    const bool show = play_state_ == EditorPlayState::edit && scene.valid(selected_node_);
    const auto placement = placement_pick_.node == selected_node_ ? placement_pick_.placement : 0;
    renderer.set_editor_selection(scene, show ? ScenePick{selected_node_, placement} : ScenePick{},
                                  show ? additional_selection() : std::span<const SceneNodeId>{});
}

bool EditorUi::request_viewport_pick(const SceneDocument& scene, Renderer& renderer, glm::vec2 uv,
                                     bool extend, SceneNodeId restrict_to, std::uint64_t token) const {
    return play_state_ == EditorPlayState::edit && renderer.request_viewport_pick({
        .uv = uv, .document = scene.instance_id(), .revision = scene.content_revision(),
        .selection_epoch = selection_epoch_, .token = token, .restrict_to = restrict_to, .extend = extend});
}

bool EditorUi::apply_viewport_pick(SceneDocument& scene, const ViewportPick& pick) {
    // A delayed click must not override a later hierarchy selection, an undo,
    // a scene replacement or a switch to Play. Consecutive clicks stay ordered.
    if (!pick.result || play_state_ != EditorPlayState::edit || pick.document != scene.instance_id() ||
        pick.revision != scene.content_revision() || pick.selection_epoch != selection_epoch_) return false;
    const auto hit = *pick.result;
    if (hit.node && !scene.valid(hit.node)) return false;
    if (pick.restrict_to && (pick.restrict_to != hit.node || !hit.placement)) return true;
    if (pick.extend) pick_node(scene, hit.node, true);
    else if (!select_node(scene, hit.node, hit.placement)) return false;
    selection_epoch_ = pick.selection_epoch;
    return true;
}

void EditorUi::pick_node(SceneDocument& scene, SceneNodeId id, const bool extend) {
    if (extend && !scene.valid(id)) return;
    placement_pick_ = {};
    if (!extend || !scene.valid(selected_node_)) {
        static_cast<void>(select_node(scene, id));
        return;
    }
    ++selection_epoch_;
    if (group_anchor_ != selected_node_) additional_selection_.clear();
    if (id == selected_node_) {
        if (!additional_selection_.empty()) {
            selected_node_ = additional_selection_.back();
            additional_selection_.pop_back();
        } else selected_node_ = {};
    } else if (const auto iter = std::ranges::find(additional_selection_, id); iter != additional_selection_.end()) {
        additional_selection_.erase(iter);
    } else {
        additional_selection_.push_back(selected_node_);
        selected_node_ = id;
    }
    group_anchor_ = selected_node_;
    for (auto ancestor = scene.parent(selected_node_); ancestor; ancestor = scene.parent(ancestor))
        scene.set_expanded(ancestor, true);
    hierarchy_revision_ = 0U;
    name_buffer_node_ = {};
    inspector_edit_snapshot_.reset();
    gizmo_edit_snapshot_.reset();
}

std::vector<SceneNodeId> EditorUi::selection_roots(const SceneDocument& scene) const {
    std::vector<SceneNodeId> selected;
    if (!scene.valid(selected_node_)) return selected;
    if (group_anchor_ == selected_node_) selected = additional_selection_;
    selected.push_back(selected_node_);
    std::vector<SceneNodeId> roots;
    for (const auto id : selected) {
        if (!scene.valid(id)) continue;
        auto parent = scene.parent(id);
        while (parent && std::ranges::find(selected, parent) == selected.end()) parent = scene.parent(parent);
        if (!parent) roots.push_back(id);
    }
    return roots;
}

void EditorUi::snap_selection(SceneDocument& scene, Renderer& renderer) {
    if (selection_reserved(scene, true)) { asset_error_ = "Selection reserved by an agent."; return; }
    const auto roots = selection_roots(scene);
    SceneDocument receivers(scene);
    for (auto id : roots) receivers.node(id)->get().visible = false;
    CollisionWorld world;
    world.rebuild_from_scene(receivers, {}, {&renderer, [](const void* context, SceneNodeId id) noexcept {
        return static_cast<const Renderer*>(context)->editor_node_bounds(id);
    }}, {&renderer, [](const void* context, std::string_view path) noexcept {
        return static_cast<const Renderer*>(context)->editor_model_collision(path);
    }});
    bool changed = false;
    for (auto id : roots) {
        auto matrix = scene_world_matrix(scene, id);
        if (!matrix) continue;
        const auto bounds = renderer.editor_node_bounds(id);
        glm::vec3 foot = bounds ? bounds->center : glm::vec3((*matrix)[3]);
        if (bounds) foot.y -= bounds->extent.y;
        const auto hit = world.raycast(foot + glm::vec3(0, 0.02F, 0), {0,-1,0}, camera_far);
        if (!hit || std::abs(hit->point.y - foot.y) < 0.0001F) continue;
        (*matrix)[3].y += hit->point.y - foot.y;
        if (const auto transform = scene_local_transform_from_world(scene, id, *matrix)) {
            if (!changed) checkpoint_scene(scene);
            scene.node(id)->get().transform = *transform;
            changed = true;
        }
    }
    if (changed) scene.mark_content_changed();
    scene_file_status_ = changed ? "Snapped selection to surface." : "No lower surface within snapping range.";
}

bool EditorUi::select_node(
    SceneDocument& scene,
    const SceneNodeId id, PlacementId placement) noexcept {
    if (id && !scene.valid(id)) {
        return false;
    }
    ++selection_epoch_;
    additional_selection_.clear();
    group_anchor_ = {};
    const auto selected = scene.node(id);
    focus_inspector_ = selected.has_value();
    selected_node_ = id;
    placement_pick_ = {id, placement};
    name_buffer_node_ = {};
    inspector_edit_snapshot_.reset();
    gizmo_edit_snapshot_.reset();
    std::uint32_t traversed = 0U;
    for (SceneNodeId ancestor = id ? scene.parent(id) : SceneNodeId{};
         ancestor && traversed < max_scene_nodes;
         ancestor = scene.parent(ancestor), ++traversed) {
        scene.set_expanded(ancestor, true);
    }
    hierarchy_revision_ = 0U;
    return true;
}

bool EditorUi::duplicate_selection(
    SceneDocument& scene,
    std::uint32_t& duplicated_nodes,
    std::string& error) {
    if (selection_reserved(scene, true)) { error = "Selection reserved by an agent."; return false; }
    stop_sequencer_preview(scene);
    if (play_state_ != EditorPlayState::edit ||
        !scene.valid(selected_node_)) {
        duplicated_nodes = 0U;
        error = "Select a valid scene node in Edit mode before duplicating.";
        return false;
    }
    SceneDocument snapshot = scene;
    std::vector<SceneNodeId> copies;
    duplicated_nodes = 0;
    for (const auto root : selection_roots(scene)) {
        std::uint32_t count = 0;
        const auto copy = duplicate_scene_subtree(scene, root, count, error);
        if (!copy) {
            scene = std::move(snapshot);
            duplicated_nodes = 0;
            return false;
        }
        copies.push_back(copy);
        duplicated_nodes += count;
    }
    push_undo_snapshot(std::move(snapshot));
    static_cast<void>(select_node(scene, copies.back()));
    copies.pop_back();
    additional_selection_ = std::move(copies);
    group_anchor_ = selected_node_;
    return true;
}

bool EditorUi::focus_selection(
    const SceneDocument& scene,
    Renderer& renderer,
    FlyCamera& camera) const noexcept {
    if (!scene.valid(selected_node_)) {
        return false;
    }
    glm::vec3 target{};
    float distance = 4.0F;
    if (const auto bounds = renderer.editor_node_bounds(
            selected_node_, placement_pick_.node == selected_node_ ? placement_pick_.placement : 0)) {
        target = bounds->center;
        distance = std::clamp(
            glm::length(bounds->extent) * 2.6F,
            2.5F,
            250.0F);
    } else if (const auto world =
                   scene_world_matrix(scene, selected_node_)) {
        target = glm::vec3((*world)[3]);
    } else {
        return false;
    }
    camera.focus(target, distance);
    renderer.request_exposure_reset();
    return true;
}

void EditorUi::begin_frame(
    SceneDocument& scene,
    Renderer& renderer,
    FlyCamera& camera,
    const PerformanceSnapshot& performance,
    const std::chrono::steady_clock::time_point now) {
    play_display_fps_ = static_cast<float>(performance.average_fps);
    if (game_mouse_window_id_ != 0U) {
        const SDL_Window* const captured =
            SDL_GetWindowFromID(game_mouse_window_id_);
        if (captured == nullptr || SDL_GetKeyboardFocus() != captured) {
            set_game_mouse_capture(nullptr);
        }
    }
    if (import_worker_) {
        auto atlas = import_worker_->take_thumbnails();
        if (atlas && !thumbnails_dirty_ && atlas->revision == thumbnail_revision_ && atlas->populated) {
            RenderPreview next;
            std::string error;
            if (gui_.upload(next, atlas->pixels, "Editor model previews", error)) {
                // The upload fence covers earlier submissions on the same graphics
                // queue. No current frame has referenced the old texture yet.
                thumbnail_atlas_.destroy(true);
                thumbnail_atlas_ = std::move(next);
                thumbnail_mask_ = atlas->populated;
            }
        }
    }
    gui_.new_frame();
    ImGui_ImplSDL3_NewFrame();
    ImGui::NewFrame();
    ImGuizmo::BeginFrame();
    scene_window_ = game_window_ = 0;
    main_scene_min_ = main_scene_max_ = {};
    viewport_hovered_ = viewport_focused_ = false;
    external_viewport_hovered_ = false;
    external_viewport_focused_ = false;
    process_import_pipeline();
    if (!pending_model_path_.empty() && !renderer.assets_pending()) {
        auto path = std::move(pending_model_path_);
        auto name = std::move(pending_model_name_);
        pending_model_path_.clear();
        pending_model_name_.clear();
        const auto previous_selection = selected_node_;
        selected_node_ = scene.valid(pending_model_parent_) ? pending_model_parent_ : SceneNodeId{};
        if (!add_model_asset_to_scene(scene, renderer, path, name)) {
            selected_node_ = previous_selection;
        }
    }
    if (saved_content_revision_ == 0U) {
        saved_content_revision_ = scene.content_revision();
        saved_structure_revision_ = scene.structure_revision();
    }
    const ImGuiIO& io = ImGui::GetIO();
    if (play_state_ == EditorPlayState::edit &&
        io.KeyCtrl &&
        !io.WantTextInput) {
        if (ImGui::IsKeyPressed(ImGuiKey_S, false)) {
            if (io.KeyShift && asset_import_enabled_) save_as_requested_ = true;
            else if (!io.KeyShift) save_requested_ = true;
        }
        if (ImGui::IsKeyPressed(ImGuiKey_O, false)) {
            open_requested_ = true;
        }
        if (ImGui::IsKeyPressed(ImGuiKey_I, false) &&
            !import_activity_pending()) {
            import_dialog_requested_ = true;
        }
        if (ImGui::IsKeyPressed(ImGuiKey_Z, false)) {
            static_cast<void>(undo_scene(scene));
        }
        if (ImGui::IsKeyPressed(ImGuiKey_Y, false)) {
            static_cast<void>(redo_scene(scene));
        }
    }

    if (toggle_play_requested_) {
        if (play_state_ == EditorPlayState::edit) {
            stop_sequencer_preview(scene, &renderer, &camera);
            start_play(scene);
        } else {
            stop_play(scene);
        }
        toggle_play_requested_ = false;
    }
    const bool fullscreen = (SDL_GetWindowFlags(main_window_) & SDL_WINDOW_FULLSCREEN) != 0;
    if (toggle_external_window_requested_ && !fullscreen &&
        platform_windows_enabled_ &&
        play_state_ != EditorPlayState::edit) {
        set_game_mouse_capture(nullptr);
        external_game_window_open_ =
            !external_game_window_open_;
    }
    toggle_external_window_requested_ = false;

    if (fullscreen) {
        const auto* main = ImGui::GetMainViewport();
        ImGui::DockSpaceOverViewport(0, main, ImGuiDockNodeFlags_KeepAliveOnly);
        external_drop_->region_valid = false;
        ImGui::SetNextWindowViewport(main->ID);
        ImGui::SetNextWindowPos(main->Pos);
        ImGui::SetNextWindowSize(main->Size);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0F);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0F);
        const bool visible = editor_panels::begin("##FullscreenScene", nullptr, ImGuiWindowFlags_NoDecoration |
            ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
            ImGuiWindowFlags_NoScrollWithMouse);
        ImGui::PopStyleVar(3);
        if (visible) {
            if (play_state_ == EditorPlayState::edit)
                draw_viewport_content(scene, renderer, camera, performance, now, true);
            else
                draw_scene_image(scene, renderer, performance, now, true);
        }
        ImGui::End();
    } else {
        build_workspace(scene, renderer, camera, performance, now);
    }
#ifdef NANE_TEAM_UI
    if (team_ui.enabled()) {
        if (!io.WantTextInput && ImGui::IsKeyPressed(ImGuiKey_F2,false))
            show_team(io.KeyShift ? team::Action::board : team::Action::annotate);
        if (workspace_.panels.team || team_ui.dialog || team_ui.action != team::Action::none) {
            team::Frame frame;
            frame.open = workspace_.panels.team || team_ui.action == team::Action::record;
            frame.current_folder = asset_browser_.current_directory_display().data();
            frame.editable = play_state_ == EditorPlayState::edit && !sequencer_preview_active();
            frame.scene = has_visible_scene() ? scene_texture_ : 0;
            const auto placement = placement_pick_.node == selected_node_ ? placement_pick_.placement : 0;
            const bool placing = team_ui.action == team::Action::center_asset ||
                                 team_ui.action == team::Action::place_asset ||
                                 team_ui.action == team::Action::place_canvas;
            team_ui.draw(frame, gui_, renderer, scene, camera, scene_path_,
                         placing ? ScenePick{} : ScenePick{selected_node_, placement});
            workspace_.panels.team = frame.open;
            if (frame.assets_changed && asset_browser_.refresh(asset_error_)) {
                thumbnails_dirty_ = true;
                selected_asset_.reset();
            }
            if (const auto hit = std::exchange(team_ui.picked,{}); hit.node)
                static_cast<void>(select_node(scene,hit.node,hit.placement));
        }
    }
#endif
    renderer.set_studio_grid(play_state_ == EditorPlayState::edit && !sequencer_preview_active() &&
                             grid_visible() ? 1.F : 0.F);
    process_file_commands(scene, renderer, camera);
    apply_deferred_scene_commands(scene);
}

void EditorUi::build_workspace(
    SceneDocument& scene, Renderer& renderer, FlyCamera& camera,
    const PerformanceSnapshot& performance, const std::chrono::steady_clock::time_point now) {
    // Side bars must reserve the work area before the first dock split.
    build_main_menu(scene, renderer, camera);
    const ImGuiDockNodeFlags dock_flags =
        ImGuiDockNodeFlags_PassthruCentralNode;
    const ImGuiViewport* const main_viewport =
        ImGui::GetMainViewport();
    const ImGuiID dockspace_id = ImGui::DockSpaceOverViewport(
        0U, ImGui::GetMainViewport(), dock_flags);
    bool new_layout = false;
    if (!default_layout_initialized_ ||
        reset_layout_requested_) {
        ImGuiDockNode* const node =
            ImGui::DockBuilderGetNode(dockspace_id);
        if (node != nullptr &&
            (node->IsEmpty() || reset_layout_requested_)) {
            ImGui::DockBuilderRemoveNode(dockspace_id);
            ImGui::DockBuilderAddNode(
                dockspace_id,
                ImGuiDockNodeFlags_DockSpace);
            ImGui::DockBuilderSetNodeSize(
                dockspace_id, main_viewport->WorkSize);

            ImGui::DockBuilderSetNodePos(dockspace_id, main_viewport->WorkPos);
            ImGuiID center = dockspace_id, outliner = 0, right = 0, bottom = 0;
            const auto area = main_viewport->WorkSize;
            const float width = std::clamp(area.x * .266F, 364.F, 610.F);
            const float shelf = std::clamp(area.y * .225F, 165.F, 320.F);
            ImGui::DockBuilderSplitNode(center, ImGuiDir_Down,
                std::min(.34F, shelf / std::max(1.F, area.y)), &bottom, &center);
            ImGui::DockBuilderSplitNode(center, ImGuiDir_Right,
                std::min(.47F, width / std::max(1.F, area.x)), &right, &center);
            ImGui::DockBuilderSplitNode(right, ImGuiDir_Up, .42F, &outliner, &right);
            ImGui::DockBuilderDockWindow("Scene Hierarchy", outliner);
            ImGui::DockBuilderDockWindow("Weather", outliner);
            ImGui::DockBuilderDockWindow("Participants", outliner);
            ImGui::DockBuilderDockWindow("Inspector", right);
            ImGui::DockBuilderDockWindow("Material Editor", right);
            ImGui::DockBuilderDockWindow("Renderer", outliner);
            ImGui::DockBuilderDockWindow("Landscape", outliner);
            ImGui::DockBuilderDockWindow("Assets", bottom);
            ImGui::DockBuilderDockWindow("Sequencer", bottom);
            ImGui::DockBuilderDockWindow("Navigation & AI", bottom);
            ImGui::DockBuilderDockWindow("UI & Localization", bottom);
            ImGui::DockBuilderDockWindow("Animation & Gameplay", bottom);
            ImGui::DockBuilderDockWindow("Audio & Input", bottom);
            ImGui::DockBuilderDockWindow("Scene View", center);
            ImGui::DockBuilderFinish(dockspace_id);
            new_layout = true;
            focus_inspector_ = true;
        }
        reset_layout_requested_ = false;
    }
#ifdef _WIN32
    plugin_panel.draw();
#endif
    if (workspace_.panels.participants) {
        if (editor_panels::begin("Participants", &workspace_.panels.participants, panel_flags())) {
            if (agents_) {
                agents_->panel(scene);
                if (ImGui::Button("Stop sharing")) agents_.reset();
            } else if (ImGui::Button("Share this editor")) {
                try { start_agent_host(); }
                catch (const std::exception& e) { asset_error_ = e.what(); }
            }
        }
        ImGui::End();
    }
    // All docked tabs exist on the next frame. Only select the default tabs
    // for a new layout, preserving the user's active tab when restoring.
    if (focus_default_tabs_) ImGui::SetNextWindowFocus();
    build_hierarchy(scene);
    build_inspector(scene, renderer, camera);
#ifdef NANE_EDITOR_WHITEBOX
    white_box_.draw_panel(play_state_ == EditorPlayState::edit && !sequencer_preview_active());
#endif
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0.F, 0.F});
    ImGui::SetNextWindowSize(ImVec2(900.0F, 620.0F), ImGuiCond_FirstUseEver);
    if (editor_panels::begin("Scene View", nullptr, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse))
        draw_viewport_content(scene, renderer, camera, performance, now, false);
    ImGui::End();
    ImGui::PopStyleVar();
    if (focus_default_tabs_) ImGui::SetNextWindowFocus();
    build_assets(scene, renderer);
    build_landscape(scene, renderer, camera);
    if (import_dialog_requested_) {
        queue_import_sources({});
        import_dialog_requested_ = false;
    }
    build_import_window();
    build_import_results();
    build_material_editor();
    build_audio_input_panel();
    build_animation_gameplay_panel(scene, renderer);
    build_ui_localization_panel(scene, renderer);
    build_weather_panel(scene, renderer, camera);
    build_sequencer_panel(scene, renderer, camera);
    build_navigation_ai_panel(scene, renderer, camera);
    build_performance(scene, renderer, performance);
    build_external_game_window(now);
    default_layout_initialized_ = true;
    focus_default_tabs_ = new_layout;
}

ImDrawData* EditorUi::end_frame() noexcept {
#ifdef NANE_EDITOR_WHITEBOX
    workspace_.panels.white_box = white_box_.open;
#endif
    if (previous_workspace_ != workspace_) {
        ImGui::MarkIniSettingsDirty();
        previous_workspace_ = workspace_;
    }
    ImGui::Render();
    auto* data = ImGui::GetDrawData();
    gui_.set_main_scene_region(*data, main_scene_min_, main_scene_max_, has_visible_scene());
    return data;
}

const char* EditorUi::scene_present_mode(const Renderer& renderer) const noexcept {
    return has_visible_scene() && !main_has_scene() ? detached_present_mode_ : renderer.present_mode_name();
}

bool EditorUi::main_has_scene() const noexcept {
    const auto main_id = ImGui::GetMainViewport()->ID;
    return main_id == scene_window_ || main_id == game_window_;
}

void EditorUi::finish_platform_windows(bool ui_updated, bool render, PresentPreference scene_mode) {
    if (!platform_windows_enabled_) return;
    if (ui_updated) ImGui::UpdatePlatformWindows();
    if (!render) return;
    auto& platform = ImGui::GetPlatformIO();
    for (int i = 1; i < platform.Viewports.Size; ++i) {
        auto& window = *platform.Viewports[i];
        if (window.Flags & ImGuiViewportFlags_IsMinimized) continue;
        const bool live = window.ID == scene_window_ || window.ID == game_window_;
        if (live || ui_updated) {
            const auto* actual = RenderGui::present_platform_window(window, scene_mode, !live);
            if (live) detached_present_mode_ = actual;
        }
    }
}

std::optional<RenderExtent> EditorUi::consume_viewport_resize(
    const std::chrono::steady_clock::time_point now) noexcept {
    constexpr auto debounce = std::chrono::milliseconds(140);
    if (same_extent(
            pending_viewport_extent_,
            requested_viewport_extent_) ||
        viewport_extent_changed_at_.time_since_epoch().count() == 0 ||
        now - viewport_extent_changed_at_ < debounce) {
        return std::nullopt;
    }
    requested_viewport_extent_ = pending_viewport_extent_;
    return requested_viewport_extent_;
}

void EditorUi::initialize_render_gui(Renderer& renderer) {
    gui_.initialize(renderer, true);
    known_swapchain_generation_ = renderer.swapchain_generation();
}

void EditorUi::shutdown_render_gui() noexcept {
    set_game_mouse_capture(nullptr);
    thumbnail_atlas_.destroy(true);
#ifdef NANE_TEAM_UI
    team_ui.image.reset();
#endif
    thumbnails_dirty_ = true;
    thumbnail_mask_ = 0;
    gui_.shutdown();
}

void EditorUi::register_scene_texture(Renderer& renderer) {
    scene_texture_ = gui_.register_viewport(renderer);
    known_viewport_generation_ = renderer.editor_viewport_generation();
}

void EditorUi::unregister_scene_texture() noexcept {
    gui_.unregister_texture(scene_texture_);
}

void EditorUi::build_main_menu(
    SceneDocument& scene,
    Renderer& renderer,
    FlyCamera& camera) {
    if (!ImGui::BeginMainMenuBar()) return;
    ImGui::TextDisabled("nane");
    if (ImGui::BeginMenu("File")) {
        const bool editable =
            play_state_ == EditorPlayState::edit;
        if (ImGui::MenuItem(
                "Save scene",
                "Ctrl+S",
                false,
                editable)) {
            save_requested_ = true;
        }
        if (ImGui::MenuItem("Save scene as...", "Ctrl+Shift+S", false, editable && asset_import_enabled_)) {
            save_as_requested_ = true;
        }
        if (ImGui::MenuItem(
                "Open scene",
                "Ctrl+O",
                false,
                editable)) {
            pending_open_scene_path_.clear();
            open_requested_ = true;
        }
        if (ImGui::BeginMenu("Project scenes", editable)) {
            const std::filesystem::path scenes_dir =
                asset_browser_.root() / "scenes";
            std::error_code fs_ec;
            bool any_scene = false;
            if (!asset_browser_.root().empty() &&
                std::filesystem::is_directory(scenes_dir, fs_ec) && !fs_ec) {
                std::vector<std::filesystem::path> scene_files;
                for (const auto& entry :
                     std::filesystem::directory_iterator(scenes_dir, fs_ec)) {
                    if (fs_ec) {
                        break;
                    }
                    std::error_code item_ec;
                    if (entry.is_regular_file(item_ec) && !item_ec &&
                        entry.path().extension() == ".json") {
                        scene_files.push_back(entry.path());
                    }
                }
                std::sort(scene_files.begin(), scene_files.end());
                for (const std::filesystem::path& candidate : scene_files) {
                    any_scene = true;
                    const std::string label = candidate.filename().string();
                    const bool is_current = candidate == scene_path_;
                    if (ImGui::MenuItem(label.c_str(), nullptr, is_current)) {
                        pending_open_scene_path_ = candidate;
                        open_requested_ = true;
                    }
                }
            }
            if (!any_scene) {
                ImGui::TextDisabled("No saved scenes in assets/scenes/");
            }
            ImGui::EndMenu();
        }
        if (ImGui::MenuItem(
                "Import assets...",
                "Ctrl+I",
                false,
                editable && !import_activity_pending() &&
                    asset_import_enabled_ &&
                    import_worker_ != nullptr &&
                    !import_worker_->failed())) {
            import_dialog_requested_ = true;
        }
        ImGui::Separator();
        if (!project_root_.empty()) {
#ifdef _WIN32
            if (ImGui::MenuItem("Project plugins...", nullptr, false,
                    !plugin_context.root.empty() && !plugin_panel.busy()))
                plugin_panel.open(plugin_context);
#endif
            if (ImGui::MenuItem("Build / Update Game Executable")) {
                BundleProjectRuntimeResult bundle_res{};
                std::string bundle_err;
                if (bundle_project_runtime(
                        project_root_, bundle_res, bundle_err)) {
                    scene_file_status_ =
                        "Updated game executable: " +
                        bundle_res.executable_path.filename().string();
                } else {
                    scene_file_status_ = "Game build failed: " + bundle_err;
                }
            }
            auto launch_project_tool = [&](
                const std::string_view exe_name,
                const std::string_view label) {
                if (const auto tool_exe = find_sibling_executable(exe_name)) {
                    const std::u8string u8_proj = project_root_.u8string();
                    std::string proj_utf8(u8_proj.size(), '\0');
                    std::transform(
                        u8_proj.begin(),
                        u8_proj.end(),
                        proj_utf8.begin(),
                        [](const char8_t ch) {
                            return static_cast<char>(ch);
                        });
                    const std::vector<std::string> args{
                        "--project",
                        std::move(proj_utf8),
                    };
                    std::string launch_error;
                    if (!launch_detached_executable(
                            *tool_exe, args, project_root_, launch_error)) {
                        scene_file_status_ =
                            std::string(label) + " launch failed: " + launch_error;
                    }
                } else {
                    scene_file_status_ =
                        std::string(label) + " executable was not found next to editor.";
                }
            };
            if (ImGui::MenuItem("Project Icon Utility...")) {
#if defined(_WIN32)
                launch_project_tool("nane_icon_tool.exe", "Icon Utility");
#else
                launch_project_tool("nane_icon_tool", "Icon Utility");
#endif
            }
        }
        ImGui::Separator();
        if (ImGui::MenuItem("Exit")) {
            quit_requested_ = true;
        }
        ImGui::EndMenu();
    }
    if (ImGui::BeginMenu("Edit")) {
        const bool editable = play_state_ == EditorPlayState::edit;
        if (ImGui::MenuItem(
                "Undo",
                "Ctrl+Z",
                false,
                editable && can_undo())) {
            static_cast<void>(undo_scene(scene));
        }
        if (ImGui::MenuItem(
                "Redo",
                "Ctrl+Y",
                false,
                editable && can_redo())) {
            static_cast<void>(redo_scene(scene));
        }
        ImGui::Separator();
        const bool has_selection = scene.valid(selected_node_);
        if (ImGui::MenuItem(
                "Duplicate selected",
                "Ctrl+D",
                false,
                editable && has_selection)) {
            pending_duplicate_ = selected_node_;
        }
        if (ImGui::MenuItem(
                "Delete selected",
                "Delete",
                false,
                editable && has_selection)) {
            pending_delete_ = selected_node_;
        }
        if (ImGui::MenuItem("Snap selection to surface", nullptr, false, editable && has_selection)) {
            stop_sequencer_preview(scene, &renderer, &camera);
            snap_selection(scene, renderer);
        }
        if (ImGui::MenuItem(
                "Focus selected",
                "F",
                false,
                has_selection)) {
            focus_selection_requested_ = true;
        }
        ImGui::EndMenu();
    }
    if (ImGui::BeginMenu("Scene")) {
        auto prepare_scene_edit = [&]() {
            stop_sequencer_preview(scene, &renderer, &camera);
        };
#ifdef NANE_EDITOR_WHITEBOX
        if (ImGui::MenuItem("White Box...", nullptr, &white_box_.open, play_state_ == EditorPlayState::edit)) {
            white_box_.cancel();
            if (white_box_.open) prepare_scene_edit();
        }
        ImGui::Separator();
#endif
        const SceneNodeId parent =
            scene.valid(selected_node_)
            ? selected_node_
            : SceneNodeId{};
        ImGui::BeginDisabled(agent_reserved(scene, parent));
        if (ImGui::MenuItem(
                "Add folder",
                nullptr,
                false,
                play_state_ == EditorPlayState::edit)) {
            prepare_scene_edit();
            checkpoint_scene(scene);
            selected_node_ = scene.create_node(
                "Folder", SceneNodeKind::folder, parent);
        }
        if (ImGui::MenuItem(
                "Add cube",
                nullptr,
                false,
                play_state_ == EditorPlayState::edit)) {
            prepare_scene_edit();
            checkpoint_scene(scene);
            const SceneNodeId cube = scene.create_node(
                "Cube", SceneNodeKind::cube, parent);
            if (auto node = scene.node(cube)) {
                node->get().transform.translation =
                    glm::vec3(0.0F, 0.0F, -5.0F);
                scene.mark_content_changed();
            }
            selected_node_ = cube;
        }
        if (ImGui::MenuItem("Add camera", nullptr, false,
                            play_state_ == EditorPlayState::edit)) {
            prepare_scene_edit();
            checkpoint_scene(scene);
            const SceneNodeId cam_node = scene.create_node(
                "Camera", SceneNodeKind::camera, parent);
            if (auto node = scene.node(cam_node)) {
                node->get().transform.translation = glm::vec3(0.0F, 2.0F, -5.0F);
                scene.mark_content_changed();
            }
            selected_node_ = cam_node;
        }
        for (const auto kind : {SceneNodeKind::particle_emitter, SceneNodeKind::projected_decal}) {
            const bool emitter = kind == SceneNodeKind::particle_emitter;
            if (ImGui::MenuItem(emitter ? "Add particle emitter" : "Add projected decal", nullptr,
                    false, play_state_ == EditorPlayState::edit)) {
                prepare_scene_edit();
                checkpoint_scene(scene);
                selected_node_ = scene.create_node(emitter ? "Particle emitter" : "Projected decal", kind, parent);
                if (auto node = scene.node(selected_node_)) {
                    node->get().material.base_color = emitter ? glm::vec4(1, 0.55F, 0.15F, 0.8F) :
                        glm::vec4(0.12F, 0.075F, 0.04F, 0.82F);
                    scene.mark_content_changed();
                }
            }
        }
        if (ImGui::BeginMenu("Add water", play_state_ == EditorPlayState::edit)) {
            for (const auto kind : {SceneNodeKind::ocean, SceneNodeKind::lake, SceneNodeKind::river, SceneNodeKind::stream}) {
                const auto label = to_string(kind);
                if (!ImGui::MenuItem(label.data())) continue;
                prepare_scene_edit();
                checkpoint_scene(scene);
                selected_node_ = scene.create_node(std::string(label), kind, parent);
                if (const auto node = scene.node(selected_node_); node && kind == SceneNodeKind::ocean)
                    node->get().transform.translation.y = -2.0F;
            }
            ImGui::EndMenu();
        }
        const bool can_add_light =
            play_state_ == EditorPlayState::edit &&
            scene.local_light_count() < maximum_local_lights;
        if (ImGui::MenuItem("Add point light", nullptr, false, can_add_light)) {
            prepare_scene_edit();
            checkpoint_scene(scene);
            const SceneNodeId light = scene.create_node(
                "Point Light", SceneNodeKind::point_light, parent);
            if (auto node = scene.node(light)) {
                node->get().transform.translation = glm::vec3(0.0F, 2.0F, -5.0F);
                scene.mark_content_changed();
            }
            selected_node_ = light;
        }
        if (ImGui::MenuItem("Add spot light", nullptr, false, can_add_light)) {
            prepare_scene_edit();
            checkpoint_scene(scene);
            const SceneNodeId light = scene.create_node(
                "Spot Light", SceneNodeKind::spot_light, parent);
            if (auto node = scene.node(light)) {
                node->get().transform.translation = glm::vec3(0.0F, 2.0F, -5.0F);
                scene.mark_content_changed();
            }
            selected_node_ = light;
        }
        ImGui::Separator();
        if (ImGui::MenuItem(
                "Add audio source",
                nullptr,
                false,
                play_state_ == EditorPlayState::edit)) {
            prepare_scene_edit();
            checkpoint_scene(scene);
            const SceneNodeId emitter = scene.create_node(
                "Audio Emitter", SceneNodeKind::folder, parent);
            if (emitter) {
                if (auto node = scene.node(emitter)) {
                    node->get().transform.translation =
                        glm::vec3(0.0F, 1.5F, -4.0F);
                }
                AudioSourceComponent source{};
                if (selected_asset_ &&
                    (selected_asset_->kind == AssetEntryKind::audio ||
                     selected_asset_->kind == AssetEntryKind::sound_cue) &&
                    valid_audio_asset_reference(
                        selected_asset_->relative_display)) {
                    static_cast<void>(
                        source.set_path(selected_asset_->relative_display));
                }
                static_cast<void>(scene.set_audio_source(emitter, source));
                selected_node_ = emitter;
            }
        }
        if (ImGui::MenuItem(
                "Add audio listener",
                nullptr,
                false,
                play_state_ == EditorPlayState::edit)) {
            prepare_scene_edit();
            checkpoint_scene(scene);
            const SceneNodeId listener = scene.create_node(
                "Audio Listener", SceneNodeKind::folder, parent);
            if (listener) {
                static_cast<void>(scene.set_audio_listener(
                    listener, AudioListenerComponent{}));
                selected_node_ = listener;
            }
        }
        if (ImGui::MenuItem(
                "Add reverb zone",
                nullptr,
                false,
                play_state_ == EditorPlayState::edit)) {
            prepare_scene_edit();
            checkpoint_scene(scene);
            const SceneNodeId zone = scene.create_node(
                "Reverb Zone", SceneNodeKind::folder, parent);
            if (zone) {
                static_cast<void>(scene.set_reverb_zone(
                    zone, AudioReverbZoneComponent{}));
                selected_node_ = zone;
            }
        }
        if (ImGui::MenuItem(
                "Add 3D spline",
                nullptr,
                false,
                play_state_ == EditorPlayState::edit)) {
            prepare_scene_edit();
            checkpoint_scene(scene);
            const SceneNodeId spline_node = scene.create_node(
                "Spline Path", SceneNodeKind::folder, parent);
            if (spline_node) {
                SplineComponent def_spline{};
                def_spline.basis = SplineBasis::catmull_rom;
                def_spline.closed_loop = false;
                def_spline.tension = 0.5F;
                def_spline.point_count = 4U;
                def_spline.points[0].position = glm::vec3{0.0F, 0.0F, 0.0F};
                def_spline.points[1].position = glm::vec3{4.0F, 1.0F, -4.0F};
                def_spline.points[2].position = glm::vec3{8.0F, 1.0F, -2.0F};
                def_spline.points[3].position = glm::vec3{12.0F, 0.0F, -6.0F};
                def_spline = sanitize_spline_component(def_spline);
                static_cast<void>(scene.set_spline(spline_node, def_spline));
                selected_node_ = spline_node;
                hierarchy_revision_ = 0U;
            }
        }
        ImGui::EndDisabled();
        ImGui::EndMenu();
    }
    if (ImGui::BeginMenu("Assets")) {
        if (ImGui::MenuItem(
                "Import...",
                "Ctrl+I",
                false,
                play_state_ == EditorPlayState::edit &&
                    !import_activity_pending() &&
                    asset_import_enabled_ &&
                    import_worker_ != nullptr &&
                    !import_worker_->failed())) {
            import_dialog_requested_ = true;
        }
        ImGui::EndMenu();
    }
#ifdef NANE_TEAM_UI
    if (team_ui.enabled() && ImGui::BeginMenu("Team")) {
        if (ImGui::MenuItem("Task board","Shift+F2")) show_team(team::Action::board);
        if (ImGui::MenuItem("Notes")) show_team(team::Action::notes);
        if (ImGui::MenuItem("Annotate selection","F2")) show_team(team::Action::annotate);
        if (ImGui::MenuItem("Canvas assets")) show_team(team::Action::canvas_list);
        if (ImGui::MenuItem("New Canvas from view")) show_team(team::Action::canvas);
        ImGui::MenuItem("Show Canvas markers", nullptr, &team_ui.show_markers);
        ImGui::EndMenu();
    }
#endif
    if (ImGui::BeginMenu("View")) {
        ImGui::TextDisabled("Viewport background");
        const auto backdrop = [&](const char* label, EditorBackdrop value) {
            if (ImGui::MenuItem(label, nullptr, workspace_.backdrop == value)) workspace_.backdrop = value;
        };
        backdrop("Auto (grid without sky)", EditorBackdrop::automatic);
        backdrop("Scene", EditorBackdrop::scene);
        backdrop("Studio grid", EditorBackdrop::grid);
        ImGui::Separator();
        if (ImGui::MenuItem("Wireframe", "F4", renderer.wireframe(), renderer.wireframe_supported()))
            toggle_wireframe(renderer);
        ImGui::MenuItem("Statistics", "F9", &workspace_.viewport_stats);
        ImGui::MenuItem("Skeleton", nullptr, &workspace_.skeleton);
        ImGui::MenuItem("Splines", nullptr, &workspace_.splines);
        ImGui::MenuItem("Navigation", nullptr, &workspace_.navigation);
        ImGui::EndMenu();
    }
    if (ImGui::BeginMenu("Window")) {
        ImGui::MenuItem("Participants", nullptr, &workspace_.panels.participants);
        if (renderer.weather().available())
            ImGui::MenuItem("Weather", nullptr, &workspace_.panels.weather);
        if (ImGui::MenuItem("Material Editor", nullptr, &workspace_.panels.material) &&
            !workspace_.panels.material && material_editor_ && material_editor_->dirty) {
            workspace_.panels.material = true;
            material_editor_->close_confirmation_requested = true;
        }
        ImGui::MenuItem("Audio & Input", nullptr, &workspace_.panels.audio_input);
        ImGui::MenuItem("Animation & Gameplay", nullptr, &workspace_.panels.animation_gameplay);
        ImGui::MenuItem("UI & Localization", nullptr, &workspace_.panels.ui_localization);
        ImGui::MenuItem("Sequencer", nullptr, &workspace_.panels.sequencer);
        ImGui::MenuItem("Navigation & AI", nullptr, &workspace_.panels.navigation_ai);
        ImGui::Separator();
        if (ImGui::MenuItem("Compact interface", nullptr, ui_kit_.compact())) {
            workspace_.compact_ui = !workspace_.compact_ui;
            ui_kit_.set_compact(workspace_.compact_ui);
        }
        if (ImGui::MenuItem("Reset editor layout")) {
            workspace_.panels = {};
            workspace_.panels.material = material_editor_ && material_editor_->dirty;
#ifdef NANE_EDITOR_WHITEBOX
            white_box_.open = false;
            white_box_.cancel();
#endif
            reset_layout_requested_ = true;
        }
        ImGui::EndMenu();
    }
    if (ImGui::GetContentRegionAvail().x > 240.F) {
        const float title_x = ImGui::GetWindowWidth() - 18 - ImGui::CalcTextSize(project_name_.c_str()).x;
        if (title_x > ImGui::GetCursorPosX()) {
            ImGui::SetCursorPosX(title_x);
            ImGui::TextDisabled("%s", project_name_.c_str());
        }
    }
    ImGui::EndMainMenuBar();
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(7, 3));
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImGui::GetStyleColorVec4(ImGuiCol_MenuBarBg));
    const float bar_height = std::max(ImGui::GetFrameHeight(), ui_kit_.compact() ? 26.F : 30.F);
    const bool tools = ImGui::BeginViewportSideBar("##EditorTools", ImGui::GetMainViewport(),
        ImGuiDir_Up, bar_height + 6.F, ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoDocking |
        ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::PopStyleColor();
    ImGui::PopStyleVar();
    if (tools) build_toolbar(scene, renderer, camera);
    ImGui::End();

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12, 4));
    const bool status_visible = ImGui::BeginViewportSideBar("##EditorStatus", ImGui::GetMainViewport(),
        ImGuiDir_Down, ImGui::GetFontSize() + 9.0F, ImGuiWindowFlags_NoSavedSettings |
        ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoDocking);
    ImGui::PopStyleVar();
    if (status_visible) {
        const bool dirty = scene_is_dirty(scene);
        ImGui::TextColored(EditorUiKit::color(dirty ? EditorTone::warning : EditorTone::success),
            "%s", dirty ? "Unsaved changes" : "Saved");
        if (!scene_file_status_.empty() && ImGui::IsItemHovered()) ImGui::SetTooltip("%s", scene_file_status_.c_str());
        ImGui::SameLine(0, 20);
        ImGui::TextDisabled("%s", play_state_name(play_state_));
        if (const auto selection = scene.node(selected_node_)) {
            ImGui::SameLine(0, 20);
            ImGui::TextUnformatted(selection->get().name.c_str());
        }
    }
    ImGui::End();
}

void EditorUi::build_toolbar(
    SceneDocument& scene,
    Renderer& renderer,
    FlyCamera& camera) {
    const bool editable = play_state_ == EditorPlayState::edit;
    const bool has_selection = scene.valid(selected_node_);
    const float side = std::max(ImGui::GetFrameHeight(), ui_kit_.compact() ? 26.F : 30.F);
    const float width = ImGui::GetWindowWidth();
    const auto command = [&](const char* id, EditorIcon icon, const char* hint, bool enabled, bool active = false) {
        const bool clicked = ui_kit_.icon_button(id, icon, hint, EditorButtonStyle::quiet, enabled, active);
        ImGui::SameLine(0, 2);
        return clicked;
    };
    const auto divider = [&]() {
        const auto p = ImGui::GetCursorScreenPos();
        ImGui::GetWindowDrawList()->AddLine({p.x+4,p.y+2}, {p.x+4,p.y+side-2}, ImGui::GetColorU32(ImGuiCol_Border));
        ImGui::Dummy({9,side});
        ImGui::SameLine(0, 2);
    };
    if (command("OpenScene", EditorIcon::folder, "Open scene  Ctrl+O", editable)) {
        pending_open_scene_path_.clear();
        open_requested_ = true;
    }
    if (ui_kit_.icon_button(
            "SaveScene",
            EditorIcon::save,
            editable
                ? "Save scene  Ctrl+S"
                : "Scene editing is locked during Play",
            EditorButtonStyle::quiet,
            editable)) {
        save_requested_ = true;
    }
    ImGui::SameLine(0.0F, 5.0F);
    const bool can_import =
        editable &&
        !import_activity_pending() &&
        asset_import_enabled_ &&
        import_worker_ != nullptr &&
        !import_worker_->failed();
    if (ui_kit_.icon_button(
            "ImportAssets",
            EditorIcon::import_asset,
            can_import
                ? "Import assets  Ctrl+I"
                : "Asset import is currently unavailable",
            EditorButtonStyle::quiet,
            can_import)) {
        import_dialog_requested_ = true;
    }
    ImGui::SameLine(0.0F, 12.0F);

    const float play_width = editable ? 110.F : 198.F;
    const auto fits = [&](float amount) { return ImGui::GetContentRegionAvail().x > play_width + amount; };
    if (fits(240)) {
        divider();
        const auto action = [&](const char* label, bool enabled) {
            ImGui::BeginDisabled(!enabled);
            const bool pressed = ImGui::Button(label, {0,side});
            ImGui::EndDisabled();
            ImGui::SameLine(0, 3);
            return pressed;
        };
        if (action("Undo", editable && can_undo())) static_cast<void>(undo_scene(scene));
        if (action("Redo", editable && can_redo())) static_cast<void>(redo_scene(scene));
    }
    if (fits(side * 3.F + 20.F)) {
        divider();
        const auto op = [&](EditorIcon icon, const char* label, EditorGizmoOperation value) {
            if (command(label, icon, label, editable, workspace_.operation == value)) workspace_.operation = value;
        };
        op(EditorIcon::move, "Move (W)", EditorGizmoOperation::translate);
        op(EditorIcon::rotate, "Rotate (E)", EditorGizmoOperation::rotate);
        op(EditorIcon::scale, "Scale (R)", EditorGizmoOperation::scale);
    }
    if (fits(146.F)) {
        ImGui::SetNextItemWidth(86.F);
        int space = workspace_.space == EditorGizmoSpace::world ? 0 : 1;
        if (ImGui::Combo("##Space", &space, "World\0Local\0"))
            workspace_.space = space ? EditorGizmoSpace::local : EditorGizmoSpace::world;
        ImGui::SameLine();
        ImGui::Checkbox("Snap", &workspace_.snap);
        ImGui::SameLine();
    }
    if (fits(206.F)) {
        divider();
        if (command("Duplicate", EditorIcon::add, "Duplicate selection  Ctrl+D", editable && has_selection))
            pending_duplicate_ = selected_node_;
        if (command("Frame", EditorIcon::camera, "Focus selection  F", editable && has_selection))
            focus_selection_requested_ = true;
        if (command("Grid", EditorIcon::grid, "Studio grid behind scene geometry", editable, grid_visible()))
            workspace_.backdrop = grid_visible() ? EditorBackdrop::scene : EditorBackdrop::grid;
        if (command("Wire", EditorIcon::cube, "Wireframe  F4", renderer.wireframe_supported(), renderer.wireframe()))
            toggle_wireframe(renderer);
        if (command("Stats", EditorIcon::renderer, "Frame statistics  F9", true, workspace_.viewport_stats))
            workspace_.viewport_stats = !workspace_.viewport_stats;
    }
    ImGui::SetCursorPosX(std::max(ImGui::GetCursorPosX(), width - play_width));
    if (play_state_ == EditorPlayState::edit) {
        const bool can_play = !import_activity_pending();
        if (ui_kit_.action_button(
                "Play",
                EditorIcon::play,
                "Play",
                EditorButtonStyle::primary,
                can_play)) {
            stop_sequencer_preview(scene, &renderer, &camera);
            start_play(scene);
        }
        if (!can_play &&
            ImGui::IsItemHovered(
                ImGuiHoveredFlags_AllowWhenDisabled)) {
            ImGui::SetTooltip(
                "Close or finish asset import before Play.");
        }
    } else {
        if (ui_kit_.action_button(
                "Stop",
                EditorIcon::stop,
                "Stop",
                EditorButtonStyle::danger)) {
            stop_play(scene);
        }
        ImGui::SameLine();
        if (play_state_ == EditorPlayState::playing) {
            if (ui_kit_.action_button(
                    "Pause",
                    EditorIcon::pause,
                    "Pause")) {
                set_game_mouse_capture(nullptr);
                play_state_ = EditorPlayState::paused;
            }
        } else {
            if (ui_kit_.action_button(
                    "Resume",
                    EditorIcon::resume,
                    "Resume",
                    EditorButtonStyle::secondary,
                    true,
                    true)) {
                play_state_ = EditorPlayState::playing;
                game_mouse_capture_requested_ = true;
            }
        }
    }
    ImGui::SameLine();
    const bool can_open_external =
        platform_windows_enabled_ &&
        play_state_ != EditorPlayState::edit;
    if (ui_kit_.icon_button(
            "ExternalGameWindow",
            EditorIcon::external_window,
            external_game_window_open_
                ? "Close separate game window  F6"
                : "Open game in a separate window  F6",
            EditorButtonStyle::secondary,
            can_open_external,
            external_game_window_open_)) {
        set_game_mouse_capture(nullptr);
        external_game_window_open_ =
            !external_game_window_open_;
    }
    if (!platform_windows_enabled_ &&
        ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        ImGui::SetTooltip(
            "Separate platform windows require a shared graphics/present "
            "queue and a supported desktop backend.");
    }

}

void EditorUi::handle_scene_delete_shortcut(const SceneDocument& scene) {
    if (!ImGui::IsKeyPressed(ImGuiKey_Delete, false) ||
        play_state_ != EditorPlayState::edit || !scene.valid(selected_node_) ||
        !ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) ||
        ImGui::GetIO().WantTextInput || ImGui::IsAnyItemActive() ||
        ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopup) ||
        ImGui::IsMouseDown(ImGuiMouseButton_Right) || ImGuizmo::IsUsing()) {
        return;
    }
#ifdef NANE_EDITOR_WHITEBOX
    if (white_box_.placing()) return;
#endif
    pending_delete_ = selected_node_;
}

void EditorUi::build_hierarchy(SceneDocument& scene) {
    ImGui::SetNextWindowSize(
        ImVec2(310.0F, 570.0F), ImGuiCond_FirstUseEver);
    if (!editor_panels::begin("Scene Hierarchy", nullptr, panel_flags())) {
        ImGui::End();
        return;
    }
    const bool wide = ImGui::GetContentRegionAvail().x >= 330.F;
    ImGui::SetNextItemWidth(wide ? -174.F : -1.F);
    static_cast<void>(ImGui::InputTextWithHint(
        "##HierarchyFilter",
        "Find in scene",
        hierarchy_filter_.data(),
        hierarchy_filter_.size()));
    handle_scene_delete_shortcut(scene);
    if (wide) ImGui::SameLine();
    if (ImGui::Button("Expand all")) {
        std::vector<SceneHierarchyRow> all_rows;
        all_rows.reserve(scene.size());
        scene.build_hierarchy_rows(
            all_rows, {}, SceneHierarchyScope::all);
        for (const SceneHierarchyRow& row : all_rows) {
            if (row.has_children) {
                scene.set_expanded(row.id, true);
            }
        }
    }
    ImGui::SameLine();
    if (ImGui::Button("Collapse all")) {
        std::vector<SceneHierarchyRow> all_rows;
        all_rows.reserve(scene.size());
        scene.build_hierarchy_rows(
            all_rows, {}, SceneHierarchyScope::all);
        for (const SceneHierarchyRow& row : all_rows) {
            if (row.has_children) {
                scene.set_expanded(row.id, false);
            }
        }
    }
    const bool filter_changed =
        hierarchy_filter_ != previous_hierarchy_filter_;
    if (hierarchy_revision_ != scene.structure_revision() ||
        filter_changed) {
        scene.build_hierarchy_rows(
            hierarchy_rows_, hierarchy_filter_.data());
        hierarchy_revision_ = scene.structure_revision();
        previous_hierarchy_filter_ = hierarchy_filter_;
    }

    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::GetStyleColorVec4(ImGuiCol_FrameBg));
    ImGui::BeginChild("##Outliner", {0,0});
    ImGui::PopStyleColor();
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {4.F, 1.F});
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(hierarchy_rows_.size()));
    while (clipper.Step()) {
        for (int row_index = clipper.DisplayStart;
             row_index < clipper.DisplayEnd;
             ++row_index) {
            const SceneHierarchyRow row =
                hierarchy_rows_[static_cast<std::size_t>(row_index)];
            const auto node_reference = scene.node(row.id);
            if (!node_reference) {
                continue;
            }
            SceneNode& node = node_reference->get();
            ImGui::PushID(static_cast<int>(row.id.index));
            ImGui::PushID(static_cast<int>(row.id.generation));
            const bool selected = selected_node_ == row.id || (group_anchor_ == selected_node_ &&
                std::ranges::find(additional_selection_, row.id) != additional_selection_.end());
            const char* row_label = node.name.c_str();
            std::array<char, max_scene_node_name_bytes + 72> participant_label;
            if (agents_) {
                if (const char* owner = agents_->owner(scene, row.id)) {
                    std::snprintf(participant_label.data(), participant_label.size(), "[%s] %s", owner, row_label);
                    row_label = participant_label.data();
                }
            }
            const auto row_result = hierarchy_row_input(
                ui_kit_.hierarchy_row(
                    "Node",
                    node_icon(node.kind),
                    row_label,
                    row.depth,
                    row.has_children &&
                        hierarchy_filter_[0] == '\0',
                    node.expanded,
                    selected,
                    node.visible));
            if (row_result.eye_hovered) {
                if (play_state_ != EditorPlayState::edit || sequencer_preview_active()) {
                    ImGui::SetTooltip("Visibility can only be changed in Edit mode outside Sequencer preview.");
                } else if (const char* owner = agents_ ? agents_->owner(scene, row.id, true) : nullptr) {
                    ImGui::SetTooltip("Branch reserved by %s", owner);
                } else {
                    ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                    if (row_result.visibility_toggled) {
                        checkpoint_discrete_edit(scene);
                        node.visible = !node.visible;
                        scene.mark_content_changed();
                    }
                    ImGui::SetTooltip("%s %s", node.visible ? "Hide" : "Show", node.name.c_str());
                }
            }
            if (row_result.selected) {
                pick_node(scene, row.id, ImGui::GetIO().KeyShift || ImGui::GetIO().KeyCtrl);
                focus_inspector_ = true;
            }
            if (row_result.expansion_toggled) {
                scene.set_expanded(row.id, !node.expanded);
            }
            if (row_result.allow_drag && ImGui::BeginDragDropSource()) {
                ImGui::SetDragDropPayload(
                    "NANE_SCENE_NODE",
                    &row.id,
                    sizeof(row.id));
                ImGui::TextUnformatted(node.name.c_str());
                ImGui::EndDragDropSource();
            }
            if (ImGui::BeginDragDropTarget()) {
                if (const ImGuiPayload* payload =
                        ImGui::AcceptDragDropPayload(
                            "NANE_SCENE_NODE");
                    payload != nullptr &&
                    payload->DataSize ==
                        static_cast<int>(sizeof(SceneNodeId))) {
                    const auto* dragged =
                        static_cast<const SceneNodeId*>(payload->Data);
                    pending_reparent_child_ = *dragged;
                    pending_reparent_parent_ = row.id;
                }
                ImGui::EndDragDropTarget();
            }
            if (ImGui::BeginPopupContextItem()) {
                if (ImGui::MenuItem(
                        "Duplicate",
                        "Ctrl+D",
                        false,
                        play_state_ == EditorPlayState::edit)) {
                    pending_duplicate_ = row.id;
                }
#ifdef NANE_TEAM_UI
                if (team_ui.enabled() && ImGui::MenuItem("Add note","F2") && select_node(scene,row.id))
                    show_team(team::Action::annotate);
#endif
                if (ImGui::MenuItem("Focus", "F")) {
                    static_cast<void>(select_node(scene, row.id));
                    focus_selection_requested_ = true;
                }
                ImGui::Separator();
                if (ImGui::MenuItem(
                        "Delete",
                        "Delete",
                        false,
                        play_state_ == EditorPlayState::edit)) {
                    delete_confirmation_ = row.id;
                    delete_popup_requested_ = true;
                }
                ImGui::EndPopup();
            }
            ImGui::PopID();
            ImGui::PopID();
        }
    }
#ifdef NANE_TEAM_UI
    if (team_ui.enabled() && play_state_ == EditorPlayState::edit) {
        team_ui.set_scene(scene_path_);
        team_ui.hierarchy(hierarchy_filter_.data());
    }
#endif
    ImGui::PopStyleVar();
    ImGui::EndChild();
    if (delete_popup_requested_) {
        ImGui::OpenPopup("Delete subtree?");
        delete_popup_requested_ = false;
    }
    if (ImGui::BeginPopupModal(
            "Delete subtree?",
            nullptr,
            ImGuiWindowFlags_AlwaysAutoResize)) {
        const auto candidate = scene.node(delete_confirmation_);
        if (candidate) {
            if (delete_confirmation_ == selected_node_ && !additional_selection().empty()) {
                ImGui::Text("Delete all %zu selected nodes and their children?", additional_selection().size() + 1U);
            } else {
                ImGui::Text("Delete \"%s\" and all of its children?", candidate->get().name.c_str());
            }
            ImGui::TextDisabled(
                "The deleted subtree can be restored with Undo.");
            if (ImGui::Button("Delete")) {
                pending_delete_ = delete_confirmation_;
                delete_confirmation_ = {};
                ImGui::CloseCurrentPopup();
            }
            ImGui::SameLine();
            if (ImGui::Button("Cancel")) {
                delete_confirmation_ = {};
                ImGui::CloseCurrentPopup();
            }
        } else {
            delete_confirmation_ = {};
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
    if (delete_confirmation_ &&
        !ImGui::IsPopupOpen("Delete subtree?")) {
        delete_confirmation_ = {};
    }
    char hierarchy_status[96]{};
    std::snprintf(
        hierarchy_status,
        sizeof(hierarchy_status),
        "%u OBJECTS  /  %zu VISIBLE",
        scene.size(),
        hierarchy_rows_.size());
    ui_kit_.badge(hierarchy_status, EditorTone::neutral);
    ImGui::End();
}

namespace {

[[nodiscard]] bool edit_clip_name_field(
    const char* const combo_id,
    const char* const input_id,
    std::array<char, 128U>& buffer,
    const std::vector<AnimationClip>* const clips) {
    bool modified = false;
    if (clips != nullptr && !clips->empty()) {
        const char* preview =
            buffer[0] != '\0' ? buffer.data() : "(select clip)";
        if (ImGui::BeginCombo(combo_id, preview)) {
            for (const AnimationClip& clip : *clips) {
                const bool selected =
                    std::string_view(buffer.data()) == clip.name;
                if (ImGui::Selectable(clip.name.c_str(), selected)) {
                    std::array<char, 128U> next{};
                    const std::size_t n =
                        std::min(clip.name.size(), next.size() - 1U);
                    std::memcpy(next.data(), clip.name.data(), n);
                    buffer = next;
                    modified = true;
                }
            }
            ImGui::EndCombo();
        }
    }
    if (ImGui::InputText(input_id, buffer.data(), buffer.size())) {
        modified = true;
    }
    return modified;
}

[[nodiscard]] bool edit_bone_name_field(
    const char* const combo_id,
    const char* const input_id,
    std::array<char, 64U>& buffer,
    const CookedSkeletonAsset* const skeleton) {
    bool modified = false;
    if (skeleton != nullptr && !skeleton->bones.empty()) {
        const char* preview =
            buffer[0] != '\0' ? buffer.data() : "(none)";
        if (ImGui::BeginCombo(combo_id, preview)) {
            if (ImGui::Selectable("(none)", buffer[0] == '\0')) {
                buffer.fill('\0');
                modified = true;
            }
            for (const SkeletonBone& bone : skeleton->bones) {
                const bool selected =
                    std::string_view(buffer.data()) == bone.name;
                if (ImGui::Selectable(bone.name.c_str(), selected)) {
                    std::array<char, 64U> next{};
                    const std::size_t n =
                        std::min(bone.name.size(), next.size() - 1U);
                    std::memcpy(next.data(), bone.name.data(), n);
                    buffer = next;
                    modified = true;
                }
            }
            ImGui::EndCombo();
        }
    }
    if (ImGui::InputText(input_id, buffer.data(), buffer.size())) {
        modified = true;
    }
    return modified;
}

} // namespace

void EditorUi::build_inspector(
    SceneDocument& scene,
    Renderer& renderer,
    FlyCamera& camera) {
    ImGui::SetNextWindowSize(
        ImVec2(340.0F, 570.0F), ImGuiCond_FirstUseEver);
    if (std::exchange(focus_inspector_, false)) ImGui::SetNextWindowFocus();
    if (!editor_panels::begin("Inspector", nullptr, panel_flags())) {
        ImGui::End();
        return;
    }
    // Picking in either the hierarchy or the viewport can move focus here.
    handle_scene_delete_shortcut(scene);
    const bool preview_locked = sequencer_preview_active();
    const auto selected = scene.node(selected_node_);
    if (!selected) {
        if (preview_locked) {
            ui_kit_.badge("SEQUENCER PREVIEW ACTIVE", EditorTone::warning);
            if (ui_kit_.action_button(
                    "StopPreviewEmptyInspector",
                    EditorIcon::stop,
                    "Stop Sequencer Preview",
                    EditorButtonStyle::secondary,
                    true)) {
                stop_sequencer_preview(scene, &renderer, &camera);
            }
        }
        ui_kit_.empty_state(
            EditorIcon::cube,
            "Nothing selected",
            "Choose an object in Scene Hierarchy");
        ImGui::End();
        return;
    }
    SceneNode& node = selected->get();
    const SceneNode node_before_edit = node;
    if (!additional_selection().empty()) {
        ImGui::TextColored(EditorUiKit::color(EditorTone::primary),
            "%zu selected  /  Active object", additional_selection().size() + 1U);
    }
    ui_kit_.panel_header(
        node_icon(node.kind),
        node.name.c_str(),
        to_string(node.kind).data());
#ifdef NANE_TEAM_UI
    if (team_ui.enabled()) {
        if (ImGui::SmallButton("+ Note  F2")) show_team(team::Action::annotate);
        ImGui::SameLine();
        if (ImGui::SmallButton("Notes")) show_team(team::Action::selection_notes);
        ImGui::SameLine();
        if (ImGui::SmallButton("+ Canvas")) show_team(team::Action::canvas);
    }
#endif

    if (preview_locked) {
        ui_kit_.badge("SEQUENCER PREVIEW ACTIVE", EditorTone::warning);
        ImGui::SameLine();
        if (ImGui::SmallButton("Stop Sequencer Preview")) {
            stop_sequencer_preview(scene, &renderer, &camera);
        }
    }

    const bool editable =
        play_state_ == EditorPlayState::edit && !sequencer_preview_active();
    const char* reserved_by = agents_ ? agents_->owner(scene, selected_node_, true) : nullptr;
    if (reserved_by) ImGui::TextDisabled("Branch reserved by %s. See Window > Participants.", reserved_by);
    // Keep the selected category when picking another object. Each category
    // uses the same change snapshot and undo transaction as the full inspector.
    enum class Page { object, physics, audio, animation, game, navigation };
    Page page = Page::object;
    if (ImGui::BeginTabBar("##Components", ImGuiTabBarFlags_FittingPolicyScroll)) {
        const auto tab = [&](const char* name, Page value) {
            if (editor_panels::begin_tab("Inspector",name)) {
                page = value;
                ImGui::EndTabItem();
            }
        };
        tab("Object", Page::object);
        tab("Physics", Page::physics);
        tab("Audio", Page::audio);
        if (node.kind == SceneNodeKind::model || scene.has_animator(selected_node_))
            tab("Animation", Page::animation);
        tab("Gameplay", Page::game);
        tab("Nav & AI", Page::navigation);
        ImGui::EndTabBar();
    }
    const bool object_page = page == Page::object;
    ImGui::BeginDisabled(!editable || reserved_by);
    if (name_buffer_node_ != selected_node_) {
        selected_name_buffer_.fill('\0');
        const std::size_t copy_size = std::min(
            node.name.size(), selected_name_buffer_.size() - 1U);
        std::memcpy(
            selected_name_buffer_.data(),
            node.name.data(),
            copy_size);
        name_buffer_node_ = selected_node_;
    }
    bool changed = false;
    if (object_page) {
        ui_kit_.section_header(
            EditorIcon::cube,
            "Transform");
        if (ui_kit_.begin_property_grid("TransformProperties")) {
            changed |= ui_kit_.drag_vec3(
                "Position",
                "Position",
                &node.transform.translation.x,
                0.05F,
                0.0F);
            changed |= ui_kit_.drag_vec3(
                "Rotation",
                "Rotation",
                &node.transform.rotation_degrees.x,
                0.25F,
                0.0F);
            changed |= ui_kit_.drag_vec3(
                "Scale",
                "Scale",
                &node.transform.scale.x,
                0.02F,
                1.0F,
                0.0001F,
                1000.0F);
            ui_kit_.end_property_grid();
        }
    }
    if (object_page && ui_kit_.begin_property_grid("IdentityProperties")) {
        ui_kit_.property_row("Name");
        if (ImGui::InputText(
                "##Name",
                selected_name_buffer_.data(),
                selected_name_buffer_.size())) {
            if (!inspector_edit_snapshot_) {
                // InputText mutates the temporary buffer first, so the full
                // document can still be captured before rename_node advances
                // the structure revision. This keeps dirty state correct
                // after undoing a rename.
                inspector_edit_snapshot_ = scene;
            }
            if (scene.rename_node(
                    selected_node_, selected_name_buffer_.data())) {
                hierarchy_revision_ = 0U;
            }
        }
        ui_kit_.property_row("Type");
        ui_kit_.badge(
            to_string(node.kind).data(),
            EditorTone::info);
        if (const auto node_uuid = scene.uuid(selected_node_)) {
            const auto uuid_chars = format_scene_uuid_chars(*node_uuid);
            ui_kit_.property_row("UUID");
            ImGui::TextDisabled("%.8s...", uuid_chars.data());
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                ImGui::SetTooltip("%s", uuid_chars.data());
            }
            ImGui::SameLine();
            ImGui::EndDisabled();
            if (ImGui::SmallButton("Copy##NodeUuid")) {
                ImGui::SetClipboardText(uuid_chars.data());
            }
            ImGui::BeginDisabled(!editable || reserved_by);
        }
        ui_kit_.property_row("Visible");
        changed |= ImGui::Checkbox(
            "##Visible",
            &node.visible);
        ImGui::SameLine();
        ImGui::TextDisabled(
            node.visible ? "Rendered" : "Hidden");
        if (uses_model_asset(node.kind)) {
            ui_kit_.property_row("Asset");
            ImGui::TextWrapped("%s", node.asset_path.c_str());
            if (valid_scene_asset_path(node.asset_path)) {
                ui_kit_.property_row("Impostor");
                const auto choice = model_impostor(scene.model_impostors, node.asset_path);
                int index = choice ? 1 + static_cast<int>(*choice) : 0;
                if (ImGui::Combo("##ModelImpostor", &index,
                                 "Asset default\0Off\0Spherical\0Octahedral\0Hemi-Octahedral\0")) {
                    if (!inspector_edit_snapshot_) inspector_edit_snapshot_ = scene;
                    scene.set_model_impostor(node.asset_path, index == 0 ? std::nullopt :
                        std::optional(static_cast<ImpostorType>(index - 1)));
                }
                ImGui::SetItemTooltip("Shared by all instances of this model in this scene. Missing bakes use mesh geometry.");
                if (renderer.visibility_settings().impostor_type != ImpostorType::per_model) {
                    ui_kit_.property_row("Renderer");
                    ImGui::TextWrapped("Global override active. Select Per model in Renderer.");
                }
            }
            ui_kit_.property_row("Detail AA");
            int detail_override = static_cast<int>(node.detail_aa);
            if (ImGui::Combo("##ObjectDetailAA", &detail_override, "Asset default\0Off\0Filtered coverage\0")) {
                node.detail_aa = static_cast<ObjectAntiAliasing>(detail_override);
                changed = true;
            }
        }
        ui_kit_.end_property_grid();
    }

    const bool scatter_group = node.kind == SceneNodeKind::vegetation_layer || node.kind == SceneNodeKind::vegetation_preset;
    if (object_page && (node.kind == SceneNodeKind::folder || node.kind == SceneNodeKind::model || scatter_group)) {
        ui_kit_.section_header(EditorIcon::cube, "Level of detail");
        ObjectLod parent_lod{};
        for (auto id = scene.parent(selected_node_); id; id = scene.parent(id)) {
            const auto ancestor = scene.node(id);
            if (ancestor && ancestor->get().lod) {
                parent_lod = *ancestor->get().lod;
                break;
            }
        }
        const auto controls = [&](const char* label, std::optional<ObjectLod>& value, ObjectLod inherited) {
            ImGui::PushID(label);
            bool enabled = value.has_value();
            bool edited = ImGui::Checkbox(label, &enabled);
            auto settings = value.value_or(inherited);
            ImGui::BeginDisabled(!enabled);
            if (ui_kit_.begin_property_grid("ObjectLod")) {
                ui_kit_.property_row("Detail scale");
                edited |= ImGui::SliderFloat("##Detail", &settings.detail_scale, .125F, 4.F, "%.2fx",
                    ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_Logarithmic);
                ImGui::SetItemTooltip("Higher values retain detail farther away. Applies to Mesh LOD and Cluster LOD.");
                ui_kit_.property_row("Last mesh LOD");
                int level = static_cast<int>(settings.max_level);
                edited |= ImGui::SliderInt("##Last", &level, 0, int(model_lod_count) - 1, "LOD %d", ImGuiSliderFlags_AlwaysClamp);
                settings.max_level = static_cast<unsigned>(level);
                ImGui::SetItemTooltip("Coarsest allowed mesh level. LOD 0 keeps full geometry until the impostor switch.");
                ui_kit_.property_row("Impostor scale");
                edited |= ImGui::SliderFloat("##Impostor", &settings.impostor_scale, 0.F, 4.F, "%.2fx", ImGuiSliderFlags_AlwaysClamp);
                ImGui::SetItemTooltip("Multiplies the renderer and asset switch diameter. Higher switches closer. Zero disables impostors.");
                ui_kit_.end_property_grid();
            }
            ImGui::EndDisabled();
            if (edited && settings.valid()) value = enabled ? std::optional{settings} : std::nullopt;
            ImGui::PopID();
            return edited;
        };
        changed |= controls(node.kind == SceneNodeKind::model ? "Override object LOD" : "Override group LOD",
                            node.lod, parent_lod);
        if (scatter_group) {
            const PlacementId key = placement_pick_.node == selected_node_ ? placement_pick_.placement : 0;
            if (key) {
                ImGui::TextDisabled("Patch %u   Candidate %u", unsigned(key >> 32U) + 1U,
                                    static_cast<unsigned>(key) >> 10U);
                if (key & 1023U) ImGui::TextDisabled("Stand member %u", unsigned(key & 1023U));
                auto edit = node.placement_lods ? placement_lod(*node.placement_lods, key) : std::nullopt;
                if (controls("Override picked instance", edit, node.lod.value_or(parent_lod))) {
                    std::vector<PlacementLod> list;
                    if (node.placement_lods) list = *node.placement_lods;
                    const auto it = std::ranges::lower_bound(list, key, {}, &PlacementLod::id);
                    if (it != list.end() && it->id == key) {
                        if (edit) it->lod = *edit;
                        else list.erase(it);
                    } else if (edit && list.size() < max_scene_nodes) {
                        list.insert(it, {key, *edit});
                    }
                    node.placement_lods = list.empty() ? nullptr :
                        std::make_shared<const std::vector<PlacementLod>>(std::move(list));
                    changed = true;
                }
            }
            ImGui::TextWrapped("Alt-click in the viewport to pick one instance of this group.");
            if (node.placement_lods) {
                ImGui::TextDisabled("%zu instance overrides", node.placement_lods->size());
                if (ImGui::SmallButton("Reset all instance overrides")) {
                    node.placement_lods.reset();
                    changed = true;
                }
            }
        }
    }

    if (object_page && (node.planting || node.vegetation) && nane_service<NaneScatterV1>(project_services, "nane.vegetation.scatter")) {
        if (node.planting && node.kind == SceneNodeKind::vegetation_preset)
            changed |= draw_vegetation_preset(scene, node);
        if (node.vegetation && node.kind == SceneNodeKind::vegetation_layer)
            changed |= draw_vegetation_layer(node);
    }

    if (object_page && (node.kind == SceneNodeKind::cube || node.kind == SceneNodeKind::ground)) {
        ui_kit_.section_header(
            EditorIcon::material,
            "PBR Material");
        if (ui_kit_.begin_property_grid("MaterialProperties")) {
            ui_kit_.property_row("Base color");
            changed |= ImGui::ColorEdit3(
                "##BaseColor",
                &node.material.base_color.x);
            ui_kit_.property_row("Metallic");
            changed |= ImGui::SliderFloat(
                "##Metallic",
                &node.material.metallic,
                0.0F,
                1.0F,
                "%.2f");
            ui_kit_.property_row("Roughness");
            changed |= ImGui::SliderFloat(
                "##Roughness",
                &node.material.roughness,
                minimum_pbr_roughness,
                1.0F,
                "%.2f");
            ui_kit_.property_row("Occlusion");
            changed |= ImGui::SliderFloat(
                "##AmbientOcclusion",
                &node.material.ambient_occlusion,
                0.0F,
                1.0F,
                "%.2f");
            ui_kit_.property_row("IOR");
            changed |= ImGui::DragFloat(
                "##Ior", &node.material.ior, 0.01F,
                1.0F, std::numeric_limits<float>::max(), "%.6g",
                ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_NoRoundToFormat);
            ui_kit_.property_row("Shading model");
            if (ImGui::BeginCombo("##MaterialModel", to_token(node.material.model).data())) {
                for (const auto model : {
                         MaterialModel::standard, MaterialModel::unlit,
                         MaterialModel::subsurface, MaterialModel::prototype_grid}) {
                    if (ImGui::Selectable(to_token(model).data(), node.material.model == model)) {
                        changed |= node.material.model != model;
                        node.material.model = model;
                        if (model == MaterialModel::subsurface) {
                            if (node.material.subsurface_profile == SubsurfaceProfile::none) {
                                node.material.subsurface_profile = SubsurfaceProfile::medium;
                            }
                            if (node.material.subsurface_strength <= 0.0F) {
                                node.material.subsurface_strength = 0.65F;
                            }
                        }
                    }
                }
                ImGui::EndCombo();
            }
            if (node.material.model == MaterialModel::subsurface) {
                ui_kit_.property_row("SSS profile");
                if (ImGui::BeginCombo(
                        "##SubsurfaceProfile", to_token(node.material.subsurface_profile).data())) {
                    for (const auto profile : {
                             SubsurfaceProfile::none, SubsurfaceProfile::narrow,
                             SubsurfaceProfile::medium, SubsurfaceProfile::wide,
                             SubsurfaceProfile::foliage, SubsurfaceProfile::skin}) {
                        if (ImGui::Selectable(
                                to_token(profile).data(),
                                node.material.subsurface_profile == profile)) {
                            changed |= node.material.subsurface_profile != profile;
                            node.material.subsurface_profile = profile;
                        }
                    }
                    ImGui::EndCombo();
                }
                ui_kit_.property_row("SSS strength");
                changed |= ImGui::SliderFloat(
                    "##SubsurfaceStrength", &node.material.subsurface_strength,
                    0.0F, 1.0F, "%.2f");
            }
            ui_kit_.end_property_grid();
        }
    }
    if (object_page && (node.kind == SceneNodeKind::particle_emitter || node.kind == SceneNodeKind::projected_decal)) {
        const bool emitter = node.kind == SceneNodeKind::particle_emitter;
        ui_kit_.section_header(EditorIcon::ground, emitter ? "VFX emitter" : "Decal projector");
        changed |= ImGui::ColorEdit4("Color and opacity", &node.material.base_color.x);
        if (emitter) {
            if (ImGui::BeginCombo("Apply preset", "Choose preset...")) {
                constexpr const char* names[]{"Basic", "Fire", "Smoke", "Lightning"};
                for (int i = 0; i < IM_ARRAYSIZE(names); ++i) {
                    if (ImGui::Selectable(names[i])) {
                        const auto layer = particle_preset(static_cast<ParticlePreset>(i));
                        node.vfx = layer.settings;
                        node.material.base_color = layer.color;
                        changed = true;
                    }
                }
                ImGui::EndCombo();
            }
            auto& s = node.vfx;
            int shape = static_cast<int>(s.shape);
            if (ImGui::Combo("Shape", &shape, "Soft sprite\0Flame\0Cloud\0Lightning ribbon\0Sunlit pollen\0")) {
                s.shape = static_cast<ParticleShape>(shape);
                if (s.shape == ParticleShape::ribbon) s.cpu_simulation = false;
                changed = true;
            }
            const bool ribbon = s.shape == ParticleShape::ribbon;
            constexpr auto clamp = ImGuiSliderFlags_AlwaysClamp;
            changed |= ImGui::Checkbox("Additive blending", &s.additive);
            changed |= ImGui::ColorEdit4("End tint multiplier", &s.end_tint.x);
            changed |= ImGui::SliderFloat("Brightness", &s.brightness, 0, 16, "%.2f", clamp);
            changed |= ImGui::SliderInt(ribbon ? "Segments per strand" : "Particles", &s.particles, 1, 4096, "%d", clamp);
            changed |= ImGui::SliderFloat(ribbon ? "Flash interval (s)" : "Lifetime (s)", &s.lifetime, 0.05F, 60.F, "%.2f", clamp);
            changed |= ImGui::SliderFloat("Radius (m)", &s.radius, 0.005F, 5, "%.3f", clamp);
            changed |= ImGui::SliderFloat(ribbon ? "Jitter (m)" : "Spread", &s.spread, 0, 8, "%.2f", clamp);
            changed |= ImGui::SliderInt("Seed", &s.seed, 0, 65535, "%d", clamp);
            if (ribbon) {
                changed |= ImGui::DragFloat("Length along local Y (m)", &s.beam_length, 0.05F, 0.01F, 1000.F, "%.2f", clamp);
                changed |= ImGui::SliderInt("Branches", &s.branches, 0, 4, "%d", clamp);
            } else {
                changed |= ImGui::Checkbox("Simulate on CPU", &s.cpu_simulation);
                changed |= ImGui::DragFloat("Source radius (m)", &s.source_radius, 0.02F, 0, 32, "%.2f", clamp);
                changed |= ImGui::SliderFloat("Speed (m/s)", &s.speed, 0, 32, "%.2f", clamp);
                changed |= ImGui::SliderFloat("Turbulence (m)", &s.turbulence, 0, 8, "%.2f", clamp);
                changed |= ImGui::SliderFloat("End radius multiplier", &s.end_size, 0, 16, "%.2f", clamp);
            }
        } else {
            int pattern = static_cast<int>(node.vfx.pattern);
            constexpr const char* patterns[]{"Impact", "Footprint", "Dirt", "Puddle"};
            if (ImGui::Combo("Pattern", &pattern, patterns, 4)) {
                node.vfx.pattern = static_cast<DecalPattern>(pattern);
                changed = true;
            }
        }
    }
    if (const auto kind = water_kind(node.kind); object_page && kind) {
        ui_kit_.section_header(EditorIcon::ground, to_string(node.kind).data());
        changed |= edit_water_surface(node.ocean, *kind, renderer.weather().sea_state());
        if (*kind == WaterKind::ocean && renderer.weather().available() && ImGui::Button("Open Weather"))
            workspace_.panels.weather = true;
    }
    if (object_page && (node.kind == SceneNodeKind::point_light || node.kind == SceneNodeKind::spot_light)) {
        ui_kit_.section_header(EditorIcon::light, "Punctual Light");
        if (ui_kit_.begin_property_grid("PunctualLightProperties")) {
            ui_kit_.property_row("Linear color");
            changed |= ImGui::ColorEdit3("##LightColor", &node.light.color.x);
            ui_kit_.property_row("Intensity (cd)");
            changed |= ImGui::DragFloat(
                "##LightIntensity", &node.light.intensity_candela, 1.0F,
                0.0F, 1'000'000.0F, "%.3g", ImGuiSliderFlags_AlwaysClamp);
            ui_kit_.property_row("Range (m)");
            changed |= ImGui::DragFloat(
                "##LightRange", &node.light.range, 0.05F,
                0.05F, 1'000.0F, "%.3g", ImGuiSliderFlags_AlwaysClamp);
            ui_kit_.property_row("Affect GI");
            changed |= ImGui::Checkbox("##LightAffectGI", &node.light.voxel_gi);
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort))
                ImGui::SetTooltip("Direct light stays on. SVOGI adds reflected light when Voxel indirect lighting is enabled in Renderer.");
            ui_kit_.property_row("Night only");
            changed |= ImGui::Checkbox("##LightNightOnly", &node.light.night_only);
            if (node.kind == SceneNodeKind::spot_light) {
                ui_kit_.property_row("Cast shadows");
                changed |= ImGui::Checkbox("##SpotCastShadows", &node.light.cast_shadows);
                if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort))
                    ImGui::SetTooltip("Dynamic shadows for vertical downlights (outer cone 0.82 to 69.5 degrees). "
                                      "A project selector can override which lights are active.");
                ui_kit_.property_row("Inner cone");
                changed |= ImGui::DragFloat(
                    "##SpotInner", &node.light.inner_cone_degrees, 0.1F,
                    0.0F, 89.9F, "%.2f deg", ImGuiSliderFlags_AlwaysClamp);
                ui_kit_.property_row("Outer cone");
                changed |= ImGui::DragFloat(
                    "##SpotOuter", &node.light.outer_cone_degrees, 0.1F,
                    0.1F, 90.0F, "%.2f deg", ImGuiSliderFlags_AlwaysClamp);
            }
            ui_kit_.end_property_grid();
        }
    }
    if (page == Page::physics) {
        ui_kit_.section_header(EditorIcon::cube, "Collision");
        if (const auto attached_collider = scene.collider(selected_node_)) {
            ColliderComponent edited_collider = attached_collider->get();
            bool collider_changed = false;
            bool remove_collider_requested = false;
            if (ui_kit_.begin_property_grid("ColliderProperties")) {
                ui_kit_.property_row("Enabled");
                collider_changed |= ImGui::Checkbox(
                    "##ColliderEnabled", &edited_collider.enabled);
                ui_kit_.property_row("Trigger");
                collider_changed |= ImGui::Checkbox(
                    "##ColliderTrigger", &edited_collider.is_trigger);
                ImGui::SameLine();
                ImGui::TextDisabled(
                    edited_collider.is_trigger ? "Overlap zone" : "Solid");
                ui_kit_.property_row("Shape");
                if (ImGui::BeginCombo(
                        "##ColliderShape",
                        to_token(edited_collider.shape).data())) {
                    for (const auto candidate_shape : {
                             ColliderShape::auto_bounds,
                             ColliderShape::box,
                             ColliderShape::sphere,
                             ColliderShape::capsule,
                             ColliderShape::convex_hull,
                             ColliderShape::triangle_mesh}) {
                        if (ImGui::Selectable(
                                to_token(candidate_shape).data(),
                                edited_collider.shape == candidate_shape)) {
                            collider_changed |=
                                edited_collider.shape != candidate_shape;
                            edited_collider.shape = candidate_shape;
                        }
                    }
                    ImGui::EndCombo();
                }
                collider_changed |= ui_kit_.drag_vec3(
                    "Offset",
                    "ColliderOffset",
                    &edited_collider.center_offset.x,
                    0.05F,
                    0.0F);
                const bool uses_box_extents =
                    edited_collider.shape == ColliderShape::box ||
                    (edited_collider.shape == ColliderShape::auto_bounds &&
                     node.kind != SceneNodeKind::cube &&
                     node.kind != SceneNodeKind::ground &&
                     node.kind != SceneNodeKind::model);
                if (uses_box_extents) {
                    collider_changed |= ui_kit_.drag_vec3(
                        "Half extents",
                        "ColliderExtents",
                        &edited_collider.half_extents.x,
                        0.05F,
                        1.0F,
                        minimum_collider_dimension,
                        maximum_collider_dimension);
                } else if (edited_collider.shape == ColliderShape::sphere) {
                    ui_kit_.property_row("Radius (m)");
                    collider_changed |= ImGui::DragFloat(
                        "##ColliderRadius",
                        &edited_collider.radius,
                        0.02F,
                        minimum_collider_dimension,
                        maximum_collider_dimension,
                        "%.3f",
                        ImGuiSliderFlags_AlwaysClamp);
                } else if (edited_collider.shape == ColliderShape::capsule) {
                    ui_kit_.property_row("Radius (m)");
                    collider_changed |= ImGui::DragFloat(
                        "##ColliderRadius",
                        &edited_collider.radius,
                        0.02F,
                        minimum_collider_dimension,
                        maximum_collider_dimension,
                        "%.3f",
                        ImGuiSliderFlags_AlwaysClamp);
                    ui_kit_.property_row("Half height (m)");
                    collider_changed |= ImGui::DragFloat(
                        "##ColliderHalfHeight",
                        &edited_collider.half_height,
                        0.02F,
                        0.0F,
                        maximum_collider_dimension,
                        "%.3f",
                        ImGuiSliderFlags_AlwaysClamp);
                }
                ui_kit_.property_row("Layer");
                collider_changed |= ImGui::InputScalar(
                    "##ColliderLayer",
                    ImGuiDataType_U32,
                    &edited_collider.collision_layer);
                ui_kit_.property_row("Mask (hex)");
                collider_changed |= ImGui::InputScalar(
                    "##ColliderMask",
                    ImGuiDataType_U32,
                    &edited_collider.collision_mask,
                    nullptr,
                    nullptr,
                    "%08X",
                    ImGuiInputTextFlags_CharsHexadecimal);
                ui_kit_.property_row("Component");
                if (ImGui::SmallButton("Remove collider")) {
                    remove_collider_requested = true;
                }
                ui_kit_.end_property_grid();
            }
            if (remove_collider_requested) {
                if (inspector_edit_snapshot_) {
                    push_undo_snapshot(std::move(*inspector_edit_snapshot_));
                    inspector_edit_snapshot_.reset();
                }
                checkpoint_scene(scene);
                static_cast<void>(scene.remove_collider(selected_node_));
            } else if (collider_changed) {
                edited_collider = sanitize_collider_component(edited_collider);
                if (!inspector_edit_snapshot_) {
                    inspector_edit_snapshot_ = scene;
                    if (auto previous =
                            inspector_edit_snapshot_->node(selected_node_)) {
                        previous->get() = node_before_edit;
                    }
                }
                static_cast<void>(
                    scene.set_collider(selected_node_, edited_collider));
            }
        } else {
            const bool implicit_solid =
                node.kind == SceneNodeKind::cube ||
                node.kind == SceneNodeKind::ground ||
                node.kind == SceneNodeKind::model ||
                node.kind == SceneNodeKind::terrain;
            ui_kit_.status_text(
                implicit_solid
                    ? "Implicit solid bounds active. Add Collider to customize or turn into a trigger."
                    : "No collider attached.",
                EditorTone::neutral);
            if (ui_kit_.action_button(
                    "AddColliderButton",
                    EditorIcon::add,
                    "Add Collider",
                    EditorButtonStyle::secondary,
                    editable)) {
                if (inspector_edit_snapshot_) {
                    push_undo_snapshot(std::move(*inspector_edit_snapshot_));
                    inspector_edit_snapshot_.reset();
                }
                checkpoint_scene(scene);
                ColliderComponent initial{};
                if (node.kind == SceneNodeKind::folder) {
                    initial.shape = ColliderShape::box;
                }
                static_cast<void>(scene.set_collider(selected_node_, initial));
            }
        }
    }
    if (page == Page::physics) {
        ui_kit_.section_header(EditorIcon::play, "Rigid Body");
        if (const auto attached_rb = scene.rigid_body(selected_node_)) {
            RigidBodyComponent edited_rb = attached_rb->get();
            bool rb_changed = false;
            bool remove_rb_requested = false;
            if (ui_kit_.begin_property_grid("RigidBodyProperties")) {
                ui_kit_.property_row("Enabled");
                rb_changed |= ImGui::Checkbox(
                    "##RigidBodyEnabled", &edited_rb.enabled);
                ui_kit_.property_row("Motion");
                if (ImGui::BeginCombo(
                        "##RigidBodyMotion",
                        to_token(edited_rb.motion_type).data())) {
                    for (const auto candidate_motion : {
                             RigidBodyMotionType::dynamic,
                             RigidBodyMotionType::kinematic}) {
                        if (ImGui::Selectable(
                                to_token(candidate_motion).data(),
                                edited_rb.motion_type == candidate_motion)) {
                            rb_changed |=
                                edited_rb.motion_type != candidate_motion;
                            edited_rb.motion_type = candidate_motion;
                        }
                    }
                    ImGui::EndCombo();
                }
                if (edited_rb.motion_type == RigidBodyMotionType::dynamic) {
                    ui_kit_.property_row("Mass (kg)");
                    rb_changed |= ImGui::DragFloat(
                        "##RigidBodyMass",
                        &edited_rb.mass,
                        0.1F,
                        minimum_rigid_body_mass,
                        maximum_rigid_body_mass,
                        "%.3f",
                        ImGuiSliderFlags_AlwaysClamp);
                    ui_kit_.property_row("Gravity scale");
                    rb_changed |= ImGui::DragFloat(
                        "##RigidBodyGravityScale",
                        &edited_rb.gravity_scale,
                        0.05F,
                        -maximum_rigid_body_gravity_scale,
                        maximum_rigid_body_gravity_scale,
                        "%.2f",
                        ImGuiSliderFlags_AlwaysClamp);
                    ui_kit_.property_row("Linear damping");
                    rb_changed |= ImGui::DragFloat(
                        "##RigidBodyLinearDamping",
                        &edited_rb.linear_damping,
                        0.01F,
                        0.0F,
                        maximum_rigid_body_damping,
                        "%.3f",
                        ImGuiSliderFlags_AlwaysClamp);
                    ui_kit_.property_row("Angular damping");
                    rb_changed |= ImGui::DragFloat(
                        "##RigidBodyAngularDamping",
                        &edited_rb.angular_damping,
                        0.01F,
                        0.0F,
                        maximum_rigid_body_damping,
                        "%.3f",
                        ImGuiSliderFlags_AlwaysClamp);
                    ui_kit_.property_row("Lock rotation");
                    rb_changed |= ImGui::Checkbox(
                        "##RigidBodyLockRotation", &edited_rb.lock_rotation);
                }
                ui_kit_.property_row("Friction");
                rb_changed |= ImGui::SliderFloat(
                    "##RigidBodyFriction",
                    &edited_rb.friction,
                    0.0F,
                    2.0F,
                    "%.2f",
                    ImGuiSliderFlags_AlwaysClamp);
                ui_kit_.property_row("Restitution");
                rb_changed |= ImGui::SliderFloat(
                    "##RigidBodyRestitution",
                    &edited_rb.restitution,
                    0.0F,
                    1.0F,
                    "%.2f",
                    ImGuiSliderFlags_AlwaysClamp);
                ui_kit_.property_row("Component");
                if (ImGui::SmallButton("Remove rigid body")) {
                    remove_rb_requested = true;
                }
                ui_kit_.end_property_grid();
            }
            if (remove_rb_requested) {
                if (inspector_edit_snapshot_) {
                    push_undo_snapshot(std::move(*inspector_edit_snapshot_));
                    inspector_edit_snapshot_.reset();
                }
                checkpoint_scene(scene);
                static_cast<void>(scene.remove_rigid_body(selected_node_));
            } else if (rb_changed) {
                edited_rb = sanitize_rigid_body_component(edited_rb);
                if (!inspector_edit_snapshot_) {
                    inspector_edit_snapshot_ = scene;
                    if (auto previous =
                            inspector_edit_snapshot_->node(selected_node_)) {
                        previous->get() = node_before_edit;
                    }
                }
                static_cast<void>(
                    scene.set_rigid_body(selected_node_, edited_rb));
            }
        } else {
            ui_kit_.status_text(
                "Static in world. Add Rigid Body for dynamic simulation or kinematic platforms.",
                EditorTone::neutral);
            if (ui_kit_.action_button(
                    "AddRigidBodyButton",
                    EditorIcon::add,
                    "Add Rigid Body",
                    EditorButtonStyle::secondary,
                    editable)) {
                if (inspector_edit_snapshot_) {
                    push_undo_snapshot(std::move(*inspector_edit_snapshot_));
                    inspector_edit_snapshot_.reset();
                }
                checkpoint_scene(scene);
                static_cast<void>(scene.set_rigid_body(
                    selected_node_, RigidBodyComponent{}));
            }
        }
    }
    if (page == Page::audio) {
        ui_kit_.section_header(EditorIcon::play, "Audio Source");
        if (const auto attached_src = scene.audio_source(selected_node_)) {
            AudioSourceComponent edited_src = attached_src->get();
            bool src_changed = false;
            bool remove_src_requested = false;
            if (ui_kit_.begin_property_grid("AudioSourceProperties")) {
                ui_kit_.property_row("Enabled");
                src_changed |= ImGui::Checkbox(
                    "##AudioSrcEnabled", &edited_src.enabled);
                ui_kit_.property_row("Asset / Cue");
                std::array<char, max_audio_path_bytes + 1U> path_buf{};
                std::memcpy(
                    path_buf.data(),
                    edited_src.asset_path.data(),
                    edited_src.asset_path.size());
                if (ImGui::InputTextWithHint(
                        "##AudioSrcAsset",
                        "audio/clip.naneaudio.json or .nanecue.json",
                        path_buf.data(),
                        path_buf.size())) {
                    const std::string_view candidate(path_buf.data());
                    if (edited_src.set_path(candidate)) {
                        src_changed = true;
                    }
                }
                if (ImGui::BeginDragDropTarget()) {
                    if (const ImGuiPayload* payload =
                            ImGui::AcceptDragDropPayload("NANE_ASSET_PATH");
                        payload != nullptr &&
                        payload->Data != nullptr &&
                        payload->DataSize > 1) {
                        const auto* bytes =
                            static_cast<const char*>(payload->Data);
                        const std::size_t sz =
                            static_cast<std::size_t>(payload->DataSize);
                        if (bytes[sz - 1U] == '\0') {
                            const std::string_view dropped{bytes, sz - 1U};
                            if (edited_src.set_path(dropped)) {
                                src_changed = true;
                            }
                        }
                    }
                    ImGui::EndDragDropTarget();
                }
                if (selected_asset_ &&
                    (selected_asset_->kind == AssetEntryKind::audio ||
                     selected_asset_->kind == AssetEntryKind::sound_cue) &&
                    valid_audio_asset_reference(
                        selected_asset_->relative_display)) {
                    ui_kit_.property_row("Assign");
                    if (ImGui::SmallButton("Use selected asset")) {
                        if (edited_src.set_path(
                                selected_asset_->relative_display)) {
                            src_changed = true;
                        }
                    }
                }
                if (audio_engine_ != nullptr &&
                    !edited_src.path_view().empty()) {
                    ui_kit_.property_row("Preview");
                    ImGui::EndDisabled();
                    if (ImGui::SmallButton("Play")) {
                        std::string preview_err;
                        if (!audio_engine_->play_preview(
                                edited_src.path_view(),
                                preview_err)) {
                            asset_error_ = std::move(preview_err);
                        }
                    }
                    ImGui::SameLine();
                    if (ImGui::SmallButton("Stop")) {
                        audio_engine_->stop_preview();
                    }
                    ImGui::BeginDisabled(!editable);
                }
                ui_kit_.property_row("Bus");
                if (ImGui::BeginCombo(
                        "##AudioSrcBus", to_token(edited_src.bus).data())) {
                    for (const auto candidate_bus : {
                             AudioBusId::master,
                             AudioBusId::music,
                             AudioBusId::sfx,
                             AudioBusId::voice,
                             AudioBusId::ui}) {
                        if (ImGui::Selectable(
                                to_token(candidate_bus).data(),
                                edited_src.bus == candidate_bus)) {
                            src_changed |= edited_src.bus != candidate_bus;
                            edited_src.bus = candidate_bus;
                        }
                    }
                    ImGui::EndCombo();
                }
                ui_kit_.property_row("Spatial 3D");
                src_changed |= ImGui::Checkbox(
                    "##AudioSrcSpatial", &edited_src.spatial);
                ui_kit_.property_row("Loop");
                src_changed |= ImGui::Checkbox(
                    "##AudioSrcLoop", &edited_src.loop);
                ui_kit_.property_row("Play on start");
                src_changed |= ImGui::Checkbox(
                    "##AudioSrcPlayOnStart", &edited_src.play_on_start);
                ui_kit_.property_row("Streaming");
                src_changed |= ImGui::Checkbox(
                    "##AudioSrcStreaming", &edited_src.streaming);
                ui_kit_.property_row("Volume");
                src_changed |= ImGui::SliderFloat(
                    "##AudioSrcVolume",
                    &edited_src.volume,
                    0.0F,
                    2.0F,
                    "%.2f",
                    ImGuiSliderFlags_AlwaysClamp);
                ui_kit_.property_row("Pitch");
                src_changed |= ImGui::SliderFloat(
                    "##AudioSrcPitch",
                    &edited_src.pitch,
                    0.25F,
                    4.0F,
                    "%.2f",
                    ImGuiSliderFlags_AlwaysClamp);
                ui_kit_.property_row("Volume variance");
                src_changed |= ImGui::SliderFloat(
                    "##AudioSrcVolVar",
                    &edited_src.volume_variance,
                    0.0F,
                    1.0F,
                    "%.2f",
                    ImGuiSliderFlags_AlwaysClamp);
                ui_kit_.property_row("Pitch variance");
                src_changed |= ImGui::SliderFloat(
                    "##AudioSrcPitchVar",
                    &edited_src.pitch_variance,
                    0.0F,
                    1.0F,
                    "%.2f",
                    ImGuiSliderFlags_AlwaysClamp);
                if (edited_src.spatial) {
                    ui_kit_.property_row("Attenuation");
                    if (ImGui::BeginCombo(
                            "##AudioSrcAtten",
                            to_token(edited_src.attenuation).data())) {
                        for (const auto candidate_model : {
                                 AudioAttenuationModel::inverse_clamped,
                                 AudioAttenuationModel::linear,
                                 AudioAttenuationModel::exponential}) {
                            if (ImGui::Selectable(
                                    to_token(candidate_model).data(),
                                    edited_src.attenuation ==
                                        candidate_model)) {
                                src_changed |=
                                    edited_src.attenuation != candidate_model;
                                edited_src.attenuation = candidate_model;
                            }
                        }
                        ImGui::EndCombo();
                    }
                    ui_kit_.property_row("Min distance (m)");
                    src_changed |= ImGui::DragFloat(
                        "##AudioSrcMinDist",
                        &edited_src.min_distance,
                        0.1F,
                        0.05F,
                        10'000.0F,
                        "%.2f",
                        ImGuiSliderFlags_AlwaysClamp);
                    ui_kit_.property_row("Max distance (m)");
                    src_changed |= ImGui::DragFloat(
                        "##AudioSrcMaxDist",
                        &edited_src.max_distance,
                        0.25F,
                        edited_src.min_distance,
                        100'000.0F,
                        "%.2f",
                        ImGuiSliderFlags_AlwaysClamp);
                    ui_kit_.property_row("Rolloff");
                    src_changed |= ImGui::DragFloat(
                        "##AudioSrcRolloff",
                        &edited_src.rolloff,
                        0.05F,
                        0.01F,
                        16.0F,
                        "%.2f",
                        ImGuiSliderFlags_AlwaysClamp);
                    ui_kit_.property_row("Doppler factor");
                    src_changed |= ImGui::SliderFloat(
                        "##AudioSrcDoppler",
                        &edited_src.doppler_factor,
                        0.0F,
                        5.0F,
                        "%.2f",
                        ImGuiSliderFlags_AlwaysClamp);
                    ui_kit_.property_row("Occlusion");
                    src_changed |= ImGui::Checkbox(
                        "##AudioSrcOcclusion", &edited_src.occlusion);
                    ui_kit_.property_row("Inner cone");
                    src_changed |= ImGui::SliderFloat(
                        "##AudioSrcConeIn",
                        &edited_src.inner_cone_degrees,
                        0.0F,
                        360.0F,
                        "%.0f deg",
                        ImGuiSliderFlags_AlwaysClamp);
                    ui_kit_.property_row("Outer cone");
                    src_changed |= ImGui::SliderFloat(
                        "##AudioSrcConeOut",
                        &edited_src.outer_cone_degrees,
                        edited_src.inner_cone_degrees,
                        360.0F,
                        "%.0f deg",
                        ImGuiSliderFlags_AlwaysClamp);
                    if (edited_src.outer_cone_degrees < 359.9F) {
                        ui_kit_.property_row("Outer gain");
                        src_changed |= ImGui::SliderFloat(
                            "##AudioSrcConeGain",
                            &edited_src.outer_cone_gain,
                            0.0F,
                            1.0F,
                            "%.2f",
                            ImGuiSliderFlags_AlwaysClamp);
                    }
                }
                ui_kit_.property_row("Component");
                if (ImGui::SmallButton("Remove audio source")) {
                    remove_src_requested = true;
                }
                ui_kit_.end_property_grid();
            }
            if (remove_src_requested) {
                if (inspector_edit_snapshot_) {
                    push_undo_snapshot(std::move(*inspector_edit_snapshot_));
                    inspector_edit_snapshot_.reset();
                }
                checkpoint_scene(scene);
                static_cast<void>(scene.remove_audio_source(selected_node_));
            } else if (src_changed) {
                edited_src = sanitize_audio_source_component(edited_src);
                if (!inspector_edit_snapshot_) {
                    inspector_edit_snapshot_ = scene;
                    if (auto previous =
                            inspector_edit_snapshot_->node(selected_node_)) {
                        previous->get() = node_before_edit;
                    }
                }
                static_cast<void>(
                    scene.set_audio_source(selected_node_, edited_src));
            }
        } else {
            ui_kit_.status_text(
                "No audio emitter attached.",
                EditorTone::neutral);
            if (ui_kit_.action_button(
                    "AddAudioSourceButton",
                    EditorIcon::add,
                    "Add Audio Source",
                    EditorButtonStyle::secondary,
                    editable)) {
                if (inspector_edit_snapshot_) {
                    push_undo_snapshot(std::move(*inspector_edit_snapshot_));
                    inspector_edit_snapshot_.reset();
                }
                checkpoint_scene(scene);
                AudioSourceComponent initial{};
                if (selected_asset_ &&
                    (selected_asset_->kind == AssetEntryKind::audio ||
                     selected_asset_->kind == AssetEntryKind::sound_cue) &&
                    valid_audio_asset_reference(
                        selected_asset_->relative_display)) {
                    static_cast<void>(
                        initial.set_path(selected_asset_->relative_display));
                }
                static_cast<void>(
                    scene.set_audio_source(selected_node_, initial));
            }
        }
    }
    if (page == Page::audio) {
        ui_kit_.section_header(EditorIcon::camera, "Audio Listener");
        if (const auto attached_listener =
                scene.audio_listener(selected_node_)) {
            AudioListenerComponent edited_listener = attached_listener->get();
            bool listener_changed = false;
            bool remove_listener_requested = false;
            if (ui_kit_.begin_property_grid("AudioListenerProperties")) {
                ui_kit_.property_row("Enabled");
                listener_changed |= ImGui::Checkbox(
                    "##AudioListenerEnabled", &edited_listener.enabled);
                ui_kit_.property_row("Volume scale");
                listener_changed |= ImGui::SliderFloat(
                    "##AudioListenerVol",
                    &edited_listener.volume_scale,
                    0.0F,
                    2.0F,
                    "%.2f",
                    ImGuiSliderFlags_AlwaysClamp);
                ui_kit_.property_row("Doppler scale");
                listener_changed |= ImGui::SliderFloat(
                    "##AudioListenerDoppler",
                    &edited_listener.doppler_scale,
                    0.0F,
                    5.0F,
                    "%.2f",
                    ImGuiSliderFlags_AlwaysClamp);
                ui_kit_.property_row("Component");
                if (ImGui::SmallButton("Remove audio listener")) {
                    remove_listener_requested = true;
                }
                ui_kit_.end_property_grid();
            }
            if (remove_listener_requested) {
                if (inspector_edit_snapshot_) {
                    push_undo_snapshot(std::move(*inspector_edit_snapshot_));
                    inspector_edit_snapshot_.reset();
                }
                checkpoint_scene(scene);
                static_cast<void>(
                    scene.remove_audio_listener(selected_node_));
            } else if (listener_changed) {
                edited_listener =
                    sanitize_audio_listener_component(edited_listener);
                if (!inspector_edit_snapshot_) {
                    inspector_edit_snapshot_ = scene;
                    if (auto previous =
                            inspector_edit_snapshot_->node(selected_node_)) {
                        previous->get() = node_before_edit;
                    }
                }
                static_cast<void>(scene.set_audio_listener(
                    selected_node_, edited_listener));
            }
        } else {
            if (ui_kit_.action_button(
                    "AddAudioListenerButton",
                    EditorIcon::add,
                    "Add Audio Listener",
                    EditorButtonStyle::secondary,
                    editable)) {
                if (inspector_edit_snapshot_) {
                    push_undo_snapshot(std::move(*inspector_edit_snapshot_));
                    inspector_edit_snapshot_.reset();
                }
                checkpoint_scene(scene);
                static_cast<void>(scene.set_audio_listener(
                    selected_node_, AudioListenerComponent{}));
            }
        }
    }
    if (page == Page::audio) {
        ui_kit_.section_header(EditorIcon::environment, "Reverb Zone");
        if (const auto attached_zone = scene.reverb_zone(selected_node_)) {
            AudioReverbZoneComponent edited_zone = attached_zone->get();
            bool zone_changed = false;
            bool remove_zone_requested = false;
            if (ui_kit_.begin_property_grid("ReverbZoneProperties")) {
                ui_kit_.property_row("Enabled");
                zone_changed |= ImGui::Checkbox(
                    "##ReverbZoneEnabled", &edited_zone.enabled);
                ui_kit_.property_row("Inner radius (m)");
                zone_changed |= ImGui::DragFloat(
                    "##ReverbInner",
                    &edited_zone.inner_radius,
                    0.2F,
                    0.1F,
                    10'000.0F,
                    "%.2f",
                    ImGuiSliderFlags_AlwaysClamp);
                ui_kit_.property_row("Outer radius (m)");
                zone_changed |= ImGui::DragFloat(
                    "##ReverbOuter",
                    &edited_zone.outer_radius,
                    0.2F,
                    edited_zone.inner_radius,
                    100'000.0F,
                    "%.2f",
                    ImGuiSliderFlags_AlwaysClamp);
                ui_kit_.property_row("Wet level");
                zone_changed |= ImGui::SliderFloat(
                    "##ReverbWet",
                    &edited_zone.wet_level,
                    0.0F,
                    1.0F,
                    "%.2f",
                    ImGuiSliderFlags_AlwaysClamp);
                ui_kit_.property_row("Decay (s)");
                zone_changed |= ImGui::SliderFloat(
                    "##ReverbDecay",
                    &edited_zone.decay_seconds,
                    0.1F,
                    20.0F,
                    "%.2f s",
                    ImGuiSliderFlags_AlwaysClamp);
                ui_kit_.property_row("HF damping");
                zone_changed |= ImGui::SliderFloat(
                    "##ReverbDamping",
                    &edited_zone.damping,
                    0.0F,
                    1.0F,
                    "%.2f",
                    ImGuiSliderFlags_AlwaysClamp);
                ui_kit_.property_row("Component");
                if (ImGui::SmallButton("Remove reverb zone")) {
                    remove_zone_requested = true;
                }
                ui_kit_.end_property_grid();
            }
            if (remove_zone_requested) {
                if (inspector_edit_snapshot_) {
                    push_undo_snapshot(std::move(*inspector_edit_snapshot_));
                    inspector_edit_snapshot_.reset();
                }
                checkpoint_scene(scene);
                static_cast<void>(scene.remove_reverb_zone(selected_node_));
            } else if (zone_changed) {
                edited_zone =
                    sanitize_audio_reverb_zone_component(edited_zone);
                if (!inspector_edit_snapshot_) {
                    inspector_edit_snapshot_ = scene;
                    if (auto previous =
                            inspector_edit_snapshot_->node(selected_node_)) {
                        previous->get() = node_before_edit;
                    }
                }
                static_cast<void>(
                    scene.set_reverb_zone(selected_node_, edited_zone));
            }
        } else {
            if (ui_kit_.action_button(
                    "AddReverbZoneButton",
                    EditorIcon::add,
                    "Add Reverb Zone",
                    EditorButtonStyle::secondary,
                    editable)) {
                if (inspector_edit_snapshot_) {
                    push_undo_snapshot(std::move(*inspector_edit_snapshot_));
                    inspector_edit_snapshot_.reset();
                }
                checkpoint_scene(scene);
                static_cast<void>(scene.set_reverb_zone(
                    selected_node_, AudioReverbZoneComponent{}));
            }
        }
    }
    if (page == Page::animation) {
        ui_kit_.section_header(EditorIcon::play, "Animator");
        const CookedSkeletonAsset* const skeleton = !node.asset_path.empty()
            ? renderer.find_model_skeleton(node.asset_path)
            : nullptr;
        const std::vector<AnimationClip>* const clips = !node.asset_path.empty()
            ? renderer.find_model_animations(node.asset_path)
            : nullptr;
        if (skeleton != nullptr) {
            char skel_badge[64]{};
            std::snprintf(
                skel_badge,
                sizeof(skel_badge),
                "%zu BONES  %zu CLIPS",
                skeleton->bones.size(),
                clips != nullptr ? clips->size() : 0U);
            ui_kit_.badge(skel_badge, EditorTone::info);
        } else {
            ui_kit_.status_text(
                "No skeleton loaded on model; CPU/MCP values will be stored.",
                EditorTone::neutral);
        }

        if (const auto attached_anim = scene.animator(selected_node_)) {
            AnimatorComponent edited_anim = attached_anim->get();
            bool anim_changed = false;
            bool remove_anim_requested = false;
            if (ui_kit_.begin_property_grid("AnimatorProperties")) {
                ui_kit_.property_row("Blend mode");
                constexpr std::array<AnimatorBlendMode, 5U> kModes{
                    AnimatorBlendMode::single_clip,
                    AnimatorBlendMode::blend_space_1d,
                    AnimatorBlendMode::blend_space_2d,
                    AnimatorBlendMode::state_machine,
                    AnimatorBlendMode::motion_matching,
                };
                const auto mode_label =
                    [](const AnimatorBlendMode m) -> const char* {
                    switch (m) {
                    case AnimatorBlendMode::single_clip: return "Single Clip";
                    case AnimatorBlendMode::blend_space_1d:
                        return "Blend Space 1D";
                    case AnimatorBlendMode::blend_space_2d:
                        return "Blend Space 2D";
                    case AnimatorBlendMode::state_machine:
                        return "State Machine";
                    case AnimatorBlendMode::motion_matching:
                        return "Motion Matching";
                    }
                    return "Single Clip";
                };
                if (ImGui::BeginCombo(
                        "##AnimatorBlendMode", mode_label(edited_anim.mode))) {
                    for (const AnimatorBlendMode m : kModes) {
                        const bool is_sel = edited_anim.mode == m;
                        if (ImGui::Selectable(mode_label(m), is_sel)) {
                            edited_anim.mode = m;
                            anim_changed = true;
                        }
                    }
                    ImGui::EndCombo();
                }

                ui_kit_.property_row("Primary clip");
                anim_changed |= edit_clip_name_field(
                    "##AnimatorClipCombo",
                    "##AnimatorClipInput",
                    edited_anim.clip_name,
                    clips);

                ui_kit_.property_row("Secondary clip");
                anim_changed |= edit_clip_name_field(
                    "##AnimatorSecondaryCombo",
                    "##AnimatorSecondaryInput",
                    edited_anim.secondary_clip_name,
                    clips);

                ui_kit_.property_row("Upper-body bone");
                anim_changed |= edit_bone_name_field(
                    "##AnimatorUpperBoneCombo",
                    "##AnimatorUpperBoneInput",
                    edited_anim.upper_body_root_bone,
                    skeleton);

                ui_kit_.property_row("Upper weight");
                anim_changed |= ImGui::SliderFloat(
                    "##AnimatorUpperWeight",
                    &edited_anim.upper_body_weight,
                    0.0F,
                    1.0F,
                    "%.2f",
                    ImGuiSliderFlags_AlwaysClamp);

                ui_kit_.property_row("Upper additive");
                anim_changed |= ImGui::Checkbox(
                    "##AnimatorUpperAdditive",
                    &edited_anim.upper_body_additive);

                ui_kit_.property_row("Playing / Loop");
                anim_changed |= ImGui::Checkbox(
                    "Playing##AnimatorPlaying", &edited_anim.playing);
                ImGui::SameLine();
                anim_changed |= ImGui::Checkbox(
                    "Loop##AnimatorLooping", &edited_anim.looping);

                ui_kit_.property_row("Playback speed");
                anim_changed |= ImGui::DragFloat(
                    "##AnimatorSpeed",
                    &edited_anim.playback_speed,
                    0.05F,
                    -10.0F,
                    10.0F,
                    "%.2fx");

                ui_kit_.property_row(edited_anim.mode == AnimatorBlendMode::motion_matching
                    ? "Forward m/s / Turn rad/s" : "Blend X / Y");
                anim_changed |= ImGui::DragFloat2(
                    "##AnimatorBlendParams",
                    &edited_anim.param_x,
                    0.05F,
                    -100.0F,
                    100.0F,
                    "%.2f");

                ui_kit_.property_row("Root motion");
                anim_changed |= ImGui::Checkbox(
                    "##AnimatorRootMotion",
                    &edited_anim.root_motion_enabled);

                ui_kit_.property_row("Foot IK");
                anim_changed |= ImGui::Checkbox(
                    "Enable##AnimatorFootIk", &edited_anim.foot_ik_enabled);
                ImGui::SameLine();
                ImGui::SetNextItemWidth(-FLT_MIN);
                anim_changed |= ImGui::SliderFloat(
                    "##AnimatorFootIkWeight",
                    &edited_anim.foot_ik_weight,
                    0.0F,
                    1.0F,
                    "%.2f",
                    ImGuiSliderFlags_AlwaysClamp);

                ui_kit_.property_row("Look-At IK");
                anim_changed |= ImGui::Checkbox(
                    "Enable##AnimatorLookAtIk", &edited_anim.look_at_ik_enabled);
                ImGui::SameLine();
                ImGui::SetNextItemWidth(-FLT_MIN);
                anim_changed |= ImGui::SliderFloat(
                    "##AnimatorLookAtWeight",
                    &edited_anim.look_at_ik_weight,
                    0.0F,
                    1.0F,
                    "%.2f",
                    ImGuiSliderFlags_AlwaysClamp);

                anim_changed |= ui_kit_.drag_vec3(
                    "##AnimatorLookTarget",
                    "Look target",
                    &edited_anim.look_at_target_world.x,
                    0.05F,
                    0.0F);

                ui_kit_.property_row("Component");
                if (ImGui::SmallButton("Remove animator")) {
                    remove_anim_requested = true;
                }
                ui_kit_.end_property_grid();
            }

            if (remove_anim_requested) {
                if (inspector_edit_snapshot_) {
                    push_undo_snapshot(std::move(*inspector_edit_snapshot_));
                    inspector_edit_snapshot_.reset();
                }
                checkpoint_scene(scene);
                static_cast<void>(scene.remove_animator(selected_node_));
                if (edit_animator_preview_ != nullptr) {
                    edit_animator_preview_->clear_preview(selected_node_);
                }
                renderer.remove_skinned_model_pose(selected_node_);
            } else if (anim_changed) {
                edited_anim = sanitize_animator_component(edited_anim);
                if (!inspector_edit_snapshot_) {
                    inspector_edit_snapshot_ = scene;
                    if (auto previous =
                            inspector_edit_snapshot_->node(selected_node_)) {
                        previous->get() = node_before_edit;
                    }
                }
                static_cast<void>(
                    scene.set_animator(selected_node_, edited_anim));
            }

            if (editable &&
                edit_animator_preview_ != nullptr &&
                clips != nullptr &&
                !clips->empty()) {
                const AnimatorNodeRuntime* const preview_rt =
                    edit_animator_preview_->node_runtime(selected_node_);
                float clip_duration = 1.0F;
                for (const AnimationClip& clip : *clips) {
                    if (clip.name == edited_anim.clip_name_view() ||
                        (edited_anim.clip_name_view().empty() &&
                         &clip == &clips->front())) {
                        clip_duration = std::max(clip.duration_seconds, 0.05F);
                        break;
                    }
                }
                float scrub_t = preview_rt != nullptr
                    ? std::clamp(preview_rt->current_time, 0.0F, clip_duration)
                    : std::clamp(
                          edited_anim.start_time_seconds, 0.0F, clip_duration);
                const std::string_view active_clip =
                    !edited_anim.clip_name_view().empty()
                        ? edited_anim.clip_name_view()
                        : std::string_view(clips->front().name);

                if (ui_kit_.action_button(
                        "PreviewAnimPlayButton",
                        EditorIcon::play,
                        "Preview Play",
                        EditorButtonStyle::secondary,
                        editable)) {
                    edit_animator_preview_->set_preview(
                        selected_node_, active_clip, true, scrub_t);
                }
                ImGui::SameLine();
                if (ui_kit_.action_button(
                        "PreviewAnimPauseButton",
                        EditorIcon::pause,
                        "Pause",
                        EditorButtonStyle::secondary,
                        editable)) {
                    edit_animator_preview_->set_preview(
                        selected_node_, active_clip, false, scrub_t);
                }
                ImGui::SameLine();
                if (ui_kit_.action_button(
                        "PreviewAnimStopButton",
                        EditorIcon::stop,
                        "Stop",
                        EditorButtonStyle::secondary,
                        editable)) {
                    edit_animator_preview_->clear_preview(selected_node_);
                    renderer.remove_skinned_model_pose(selected_node_);
                }
                ImGui::SetNextItemWidth(-FLT_MIN);
                if (ImGui::SliderFloat(
                        "##PreviewScrub",
                        &scrub_t,
                        0.0F,
                        clip_duration,
                        "Time %.2fs",
                        ImGuiSliderFlags_AlwaysClamp)) {
                    edit_animator_preview_->set_preview(
                        selected_node_, active_clip, false, scrub_t);
                }
            }
        } else {
            if (ui_kit_.action_button(
                    "AddAnimatorButton",
                    EditorIcon::add,
                    "Add Animator",
                    EditorButtonStyle::secondary,
                    editable)) {
                if (inspector_edit_snapshot_) {
                    push_undo_snapshot(std::move(*inspector_edit_snapshot_));
                    inspector_edit_snapshot_.reset();
                }
                checkpoint_scene(scene);
                AnimatorComponent initial{};
                if (clips != nullptr && !clips->empty()) {
                    static_cast<void>(
                        initial.set_clip_name(clips->front().name));
                }
                static_cast<void>(scene.set_animator(selected_node_, initial));
            }
        }
    }
    if (page == Page::game) {
        ui_kit_.section_header(EditorIcon::cube, "Gameplay");
        if (const auto attached_gp = scene.gameplay(selected_node_)) {
            GameplayComponent edited_gp = attached_gp->get();
            bool gp_changed = false;
            bool remove_gp_requested = false;
            if (ui_kit_.begin_property_grid("GameplayProperties")) {
                ui_kit_.property_row("Enabled");
                gp_changed |= ImGui::Checkbox(
                    "Active##GameplayEnabled", &edited_gp.enabled);
                ImGui::SameLine();
                gp_changed |= ImGui::Checkbox(
                    "Save state##GameplayPersist",
                    &edited_gp.persist_save_state);

                ui_kit_.property_row("Behavior");
                constexpr std::array<const char*, 10U> kBehaviors{
                    "patrol",
                    "collectible",
                    "health_pack",
                    "door",
                    "interactable",
                    "dialogue",
                    "trigger_zone",
                    "destructible",
                    "cutscene_trigger",
                    "spline_mover",
                };
                if (ImGui::BeginCombo(
                        "##GameplayBehaviorCombo",
                        edited_gp.behavior[0] != '\0'
                            ? edited_gp.behavior.data()
                            : "interactable")) {
                    for (const char* const b : kBehaviors) {
                        const bool is_sel =
                            std::string_view(edited_gp.behavior.data()) == b;
                        if (ImGui::Selectable(b, is_sel)) {
                            static_cast<void>(edited_gp.set_behavior(b));
                            gp_changed = true;
                        }
                    }
                    ImGui::EndCombo();
                }
                gp_changed |= ImGui::InputText(
                    "##GameplayBehaviorInput",
                    edited_gp.behavior.data(),
                    edited_gp.behavior.size());

                ui_kit_.property_row("Tag");
                gp_changed |= ImGui::InputText(
                    "##GameplayTagInput",
                    edited_gp.tag.data(),
                    edited_gp.tag.size());

                ui_kit_.property_row("Sound cue");
                gp_changed |= ImGui::InputText(
                    "##GameplaySoundCue",
                    edited_gp.on_trigger_sound_cue.data(),
                    edited_gp.on_trigger_sound_cue.size());

                ui_kit_.property_row("Health / Max");
                gp_changed |= ImGui::DragFloat2(
                    "##GameplayHealthPair",
                    &edited_gp.health,
                    1.0F,
                    0.0F,
                    1'000'000.0F,
                    "%.1f");

                ui_kit_.property_row("Move speed");
                gp_changed |= ImGui::DragFloat(
                    "##GameplayMoveSpeed",
                    &edited_gp.move_speed,
                    0.1F,
                    0.0F,
                    1'000.0F,
                    "%.2f m/s");

                ui_kit_.property_row("Interact radius");
                gp_changed |= ImGui::DragFloat(
                    "##GameplayInteractRadius",
                    &edited_gp.interaction_radius,
                    0.05F,
                    0.05F,
                    1'000.0F,
                    "%.2f m");

                gp_changed |= ui_kit_.drag_vec3(
                    "##GameplayPatrolA",
                    "Patrol A",
                    &edited_gp.patrol_point_a.x,
                    0.05F,
                    0.0F);
                gp_changed |= ui_kit_.drag_vec3(
                    "##GameplayPatrolB",
                    "Patrol B",
                    &edited_gp.patrol_point_b.x,
                    0.05F,
                    0.0F);

                ui_kit_.property_row("Target UUID");
                std::array<char, 40U> target_uuid_buf{};
                if (edited_gp.target_node_uuid) {
                    const std::string formatted =
                        format_scene_uuid(edited_gp.target_node_uuid);
                    const std::size_t n = std::min(
                        formatted.size(), target_uuid_buf.size() - 1U);
                    std::memcpy(target_uuid_buf.data(), formatted.data(), n);
                }
                if (ImGui::InputText(
                        "##GameplayTargetUuid",
                        target_uuid_buf.data(),
                        target_uuid_buf.size(),
                        ImGuiInputTextFlags_EnterReturnsTrue)) {
                    const std::string_view typed(target_uuid_buf.data());
                    if (typed.empty()) {
                        edited_gp.target_node_uuid = {};
                        gp_changed = true;
                    } else if (const auto parsed = parse_scene_uuid(typed)) {
                        edited_gp.target_node_uuid = *parsed;
                        gp_changed = true;
                    }
                }
                if (edited_gp.target_node_uuid) {
                    ImGui::SameLine();
                    if (ImGui::SmallButton("Clear##ClearTargetUuid")) {
                        edited_gp.target_node_uuid = {};
                        gp_changed = true;
                    }
                }

                ui_kit_.property_row("Params 0 / 1");
                gp_changed |= ImGui::DragFloat2(
                    "##GameplayCustomParams",
                    &edited_gp.custom_param_0,
                    0.1F,
                    -100'000.0F,
                    100'000.0F,
                    "%.2f");

                ui_kit_.property_row("Component");
                if (ImGui::SmallButton("Remove gameplay")) {
                    remove_gp_requested = true;
                }
                ui_kit_.end_property_grid();
            }

            if (remove_gp_requested) {
                if (inspector_edit_snapshot_) {
                    push_undo_snapshot(std::move(*inspector_edit_snapshot_));
                    inspector_edit_snapshot_.reset();
                }
                checkpoint_scene(scene);
                static_cast<void>(scene.remove_gameplay(selected_node_));
            } else if (gp_changed) {
                edited_gp = sanitize_gameplay_component(edited_gp);
                if (!valid_gameplay_component(edited_gp)) {
                    edited_gp.on_trigger_sound_cue.fill('\0');
                }
                if (!inspector_edit_snapshot_) {
                    inspector_edit_snapshot_ = scene;
                    if (auto previous =
                            inspector_edit_snapshot_->node(selected_node_)) {
                        previous->get() = node_before_edit;
                    }
                }
                static_cast<void>(
                    scene.set_gameplay(selected_node_, edited_gp));
            }
        } else {
            if (ui_kit_.action_button(
                    "AddGameplayButton",
                    EditorIcon::add,
                    "Add Gameplay",
                    EditorButtonStyle::secondary,
                    editable)) {
                if (inspector_edit_snapshot_) {
                    push_undo_snapshot(std::move(*inspector_edit_snapshot_));
                    inspector_edit_snapshot_.reset();
                }
                checkpoint_scene(scene);
                GameplayComponent initial{};
                static_cast<void>(initial.set_behavior("interactable"));
                initial.patrol_point_a = node.transform.translation;
                initial.patrol_point_b =
                    node.transform.translation + glm::vec3(0.0F, 0.0F, 4.0F);
                static_cast<void>(scene.set_gameplay(selected_node_, initial));
            }
        }
    }
    if (page == Page::game) {
        ui_kit_.section_header(EditorIcon::eye, "UI Marker");
        if (const auto existing_um = scene.ui_marker(selected_node_)) {
            UiMarkerComponent edited_um = existing_um->get();
            bool um_changed = false;
            bool remove_um_requested = false;
            if (ui_kit_.begin_property_grid("UiMarkerGrid")) {
                ui_kit_.property_row("Enabled");
                um_changed |= ImGui::Checkbox("##UiMarkerEnabled", &edited_um.enabled);

                ui_kit_.property_row("Kind");
                constexpr std::array<UiMarkerKind, 6U> kMarkerKinds{
                    UiMarkerKind::objective,
                    UiMarkerKind::waypoint,
                    UiMarkerKind::interact,
                    UiMarkerKind::speaker,
                    UiMarkerKind::hazard,
                    UiMarkerKind::info,
                };
                if (ImGui::BeginCombo("##UiMarkerKind", to_string(edited_um.kind).data())) {
                    for (const UiMarkerKind kind : kMarkerKinds) {
                        const bool is_sel = edited_um.kind == kind;
                        if (ImGui::Selectable(to_string(kind).data(), is_sel)) {
                            edited_um.kind = kind;
                            um_changed = true;
                        }
                    }
                    ImGui::EndCombo();
                }

                ui_kit_.property_row("Label");
                um_changed |= ImGui::InputText(
                    "##UiMarkerLabel",
                    edited_um.label.data(),
                    edited_um.label.size());

                ui_kit_.property_row("Subtitle text");
                um_changed |= ImGui::InputText(
                    "##UiMarkerSubtitle",
                    edited_um.subtitle_text.data(),
                    edited_um.subtitle_text.size());

                ui_kit_.property_row("Dialogue ID");
                um_changed |= ImGui::InputText(
                    "##UiMarkerDialogueId",
                    edited_um.dialogue_id.data(),
                    edited_um.dialogue_id.size());

                um_changed |= ui_kit_.drag_vec3(
                    "##UiMarkerOffset",
                    "World offset",
                    &edited_um.world_offset.x,
                    0.05F,
                    0.0F);

                ui_kit_.property_row("Max / Fade m");
                float distances[2]{edited_um.max_distance, edited_um.fade_start_distance};
                if (ImGui::DragFloat2("##UiMarkerDist", distances, 0.5F, 0.0F, 5000.0F, "%.1f m")) {
                    edited_um.max_distance = distances[0];
                    edited_um.fade_start_distance = distances[1];
                    um_changed = true;
                }

                ui_kit_.property_row("Clamp to edge");
                um_changed |= ImGui::Checkbox("##UiMarkerClamp", &edited_um.clamp_to_screen);

                ui_kit_.property_row("Show distance");
                um_changed |= ImGui::Checkbox("##UiMarkerShowDist", &edited_um.show_distance);

                ui_kit_.property_row("Show health");
                um_changed |= ImGui::Checkbox("##UiMarkerShowHp", &edited_um.show_health_bar);

                ui_kit_.property_row("Color");
                float rgba[4]{
                    static_cast<float>(edited_um.color_rgba8 & 0xFFU) / 255.0F,
                    static_cast<float>((edited_um.color_rgba8 >> 8U) & 0xFFU) / 255.0F,
                    static_cast<float>((edited_um.color_rgba8 >> 16U) & 0xFFU) / 255.0F,
                    static_cast<float>((edited_um.color_rgba8 >> 24U) & 0xFFU) / 255.0F,
                };
                if (ImGui::ColorEdit4("##UiMarkerColor", rgba)) {
                    const auto to_u8 = [](const float v) noexcept -> std::uint8_t {
                        return static_cast<std::uint8_t>(std::clamp(std::lround(v * 255.0F), 0L, 255L));
                    };
                    edited_um.color_rgba8 = pack_rgba8(
                        to_u8(rgba[0]), to_u8(rgba[1]), to_u8(rgba[2]), to_u8(rgba[3]));
                    um_changed = true;
                }

                ui_kit_.property_row("Component");
                if (ImGui::SmallButton("Remove UI marker")) {
                    remove_um_requested = true;
                }
                ui_kit_.end_property_grid();
            }

            if (remove_um_requested) {
                if (inspector_edit_snapshot_) {
                    push_undo_snapshot(std::move(*inspector_edit_snapshot_));
                    inspector_edit_snapshot_.reset();
                }
                checkpoint_scene(scene);
                static_cast<void>(scene.remove_ui_marker(selected_node_));
            } else if (um_changed) {
                edited_um = sanitize_ui_marker_component(edited_um);
                if (!inspector_edit_snapshot_) {
                    inspector_edit_snapshot_ = scene;
                    if (auto previous =
                            inspector_edit_snapshot_->node(selected_node_)) {
                        previous->get() = node_before_edit;
                    }
                }
                static_cast<void>(scene.set_ui_marker(selected_node_, edited_um));
            }
        } else {
            if (ui_kit_.action_button(
                    "AddUiMarkerButton",
                    EditorIcon::add,
                    "Add UI Marker",
                    EditorButtonStyle::secondary,
                    editable)) {
                if (inspector_edit_snapshot_) {
                    push_undo_snapshot(std::move(*inspector_edit_snapshot_));
                    inspector_edit_snapshot_.reset();
                }
                checkpoint_scene(scene);
                UiMarkerComponent initial{};
                static_cast<void>(initial.set_label(node.name));
                static_cast<void>(scene.set_ui_marker(selected_node_, initial));
            }
        }
    }
    if (page == Page::object) {
        ui_kit_.section_header(EditorIcon::camera, "3D Spline");
        if (const auto attached_spline = scene.spline(selected_node_)) {
            SplineComponent edited_spline = attached_spline->get();
            bool spline_changed = false;
            bool remove_spline_requested = false;
            if (ui_kit_.begin_property_grid("SplineProperties")) {
                ui_kit_.property_row("Basis");
                if (ImGui::BeginCombo(
                        "##SplineBasisCombo",
                        to_token(edited_spline.basis).data())) {
                    for (const SplineBasis b : {
                             SplineBasis::linear,
                             SplineBasis::catmull_rom,
                             SplineBasis::cubic_hermite}) {
                        const bool is_sel = edited_spline.basis == b;
                        if (ImGui::Selectable(to_token(b).data(), is_sel)) {
                            edited_spline.basis = b;
                            spline_changed = true;
                        }
                    }
                    ImGui::EndCombo();
                }

                ui_kit_.property_row("Closed loop");
                spline_changed |= ImGui::Checkbox(
                    "##SplineClosedLoop", &edited_spline.closed_loop);

                ui_kit_.property_row("Tension");
                spline_changed |= ImGui::SliderFloat(
                    "##SplineTension",
                    &edited_spline.tension,
                    0.0F,
                    1.0F,
                    "%.2f",
                    ImGuiSliderFlags_AlwaysClamp);

                const glm::mat4 spline_world =
                    scene_world_matrix(scene, selected_node_)
                        .value_or(glm::mat4{1.0F});
                const SplineArcLengthTable arc =
                    build_spline_arc_table(edited_spline, spline_world);
                ui_kit_.property_row("Length / Points");
                ImGui::Text(
                    "%.2f m  (%u / %zu)",
                    arc.total_length,
                    edited_spline.point_count,
                    static_cast<std::size_t>(max_spline_control_points));

                ui_kit_.property_row("Component");
                if (ImGui::SmallButton("Remove 3D Spline")) {
                    remove_spline_requested = true;
                }
                ui_kit_.end_property_grid();
            }

            if (ImGui::SmallButton("Add Point##SplineAddPt") &&
                edited_spline.point_count < max_spline_control_points) {
                const std::uint32_t count = edited_spline.point_count;
                SplineControlPoint new_pt{};
                if (count >= 2U) {
                    const glm::vec3 d =
                        edited_spline.points[count - 1U].position -
                        edited_spline.points[count - 2U].position;
                    new_pt.position =
                        edited_spline.points[count - 1U].position +
                        (glm::dot(d, d) > 1.0e-4F
                             ? d
                             : glm::vec3{2.0F, 0.0F, 0.0F});
                } else {
                    new_pt.position =
                        glm::vec3{static_cast<float>(count) * 4.0F, 0.0F, 0.0F};
                }
                edited_spline.points[count] = new_pt;
                edited_spline.point_count = count + 1U;
                spline_changed = true;
            }
            ImGui::SameLine();
            if (ImGui::SmallButton("Remove Last##SplineRemoveLast") &&
                edited_spline.point_count > 2U) {
                edited_spline.point_count -= 1U;
                spline_changed = true;
            }

            for (std::uint32_t i = 0U; i < edited_spline.point_count; ++i) {
                ImGui::PushID(static_cast<int>(i));
                std::array<char, 32U> hdr{};
                std::snprintf(hdr.data(), hdr.size(), "Point %u", i);
                if (ImGui::TreeNodeEx(
                        hdr.data(),
                        i < 2U ? ImGuiTreeNodeFlags_DefaultOpen : 0)) {
                    spline_changed |= ui_kit_.drag_vec3(
                        "##SplinePtPos",
                        "Position",
                        &edited_spline.points[i].position.x,
                        0.05F,
                        0.0F);
                    if (edited_spline.basis == SplineBasis::cubic_hermite) {
                        spline_changed |= ui_kit_.drag_vec3(
                            "##SplinePtTin",
                            "Tangent In",
                            &edited_spline.points[i].tangent_in.x,
                            0.05F,
                            0.0F);
                        spline_changed |= ui_kit_.drag_vec3(
                            "##SplinePtTout",
                            "Tangent Out",
                            &edited_spline.points[i].tangent_out.x,
                            0.05F,
                            0.0F);
                    }
                    ImGui::SetNextItemWidth(110.0F);
                    spline_changed |= ImGui::DragFloat(
                        "Roll (deg)##SplinePtRoll",
                        &edited_spline.points[i].roll_degrees,
                        0.5F,
                        -180.0F,
                        180.0F,
                        "%.1f");
                    ImGui::SameLine();
                    ImGui::SetNextItemWidth(110.0F);
                    spline_changed |= ImGui::DragFloat(
                        "Speed##SplinePtSpeed",
                        &edited_spline.points[i].speed_scale,
                        0.02F,
                        0.01F,
                        20.0F,
                        "%.2f");
                    ImGui::TreePop();
                }
                ImGui::PopID();
            }

            if (remove_spline_requested) {
                if (inspector_edit_snapshot_) {
                    push_undo_snapshot(std::move(*inspector_edit_snapshot_));
                    inspector_edit_snapshot_.reset();
                }
                checkpoint_scene(scene);
                static_cast<void>(scene.remove_spline(selected_node_));
            } else if (spline_changed) {
                edited_spline = sanitize_spline_component(edited_spline);
                if (!inspector_edit_snapshot_) {
                    inspector_edit_snapshot_ = scene;
                    if (auto previous =
                            inspector_edit_snapshot_->node(selected_node_)) {
                        previous->get() = node_before_edit;
                    }
                }
                static_cast<void>(
                    scene.set_spline(selected_node_, edited_spline));
            }
        } else {
            if (ui_kit_.action_button(
                    "AddSplineButton",
                    EditorIcon::add,
                    "Add 3D Spline",
                    EditorButtonStyle::secondary,
                    editable)) {
                if (inspector_edit_snapshot_) {
                    push_undo_snapshot(std::move(*inspector_edit_snapshot_));
                    inspector_edit_snapshot_.reset();
                }
                checkpoint_scene(scene);
                SplineComponent initial{};
                initial.basis = SplineBasis::catmull_rom;
                initial.point_count = 3U;
                initial.points[0].position = glm::vec3{0.0F, 0.0F, 0.0F};
                initial.points[1].position = glm::vec3{4.0F, 0.5F, -3.0F};
                initial.points[2].position = glm::vec3{8.0F, 0.0F, -6.0F};
                initial = sanitize_spline_component(initial);
                static_cast<void>(scene.set_spline(selected_node_, initial));
            }
        }
    }
    if (page == Page::navigation) {
        const auto draw_uuid_target_combo = [&](const char* const combo_id,
                                                SceneUuid& target_uuid,
                                                bool& changed) {
            std::string preview = "(None / Default)";
            if (target_uuid) {
                const SceneNodeId found = scene.find_by_uuid(target_uuid);
                if (const auto nr = scene.node(found)) {
                    preview = nr->get().name + " [" +
                        format_scene_uuid(target_uuid).substr(0U, 8U) + "]";
                } else {
                    preview = format_scene_uuid(target_uuid);
                }
            }
            if (ImGui::BeginCombo(combo_id, preview.c_str())) {
                if (ImGui::Selectable("(None / Default)", !target_uuid)) {
                    target_uuid = {};
                    changed = true;
                }
                for (const SceneHierarchyRow& row : hierarchy_rows_) {
                    if (row.id == selected_node_) {
                        continue;
                    }
                    const auto cand_node = scene.node(row.id);
                    const auto cand_uuid = scene.uuid(row.id);
                    if (!cand_node || !cand_uuid) {
                        continue;
                    }
                    const std::string item_label = cand_node->get().name + " [" +
                        format_scene_uuid(*cand_uuid).substr(0U, 8U) + "]";
                    const bool is_sel = target_uuid == *cand_uuid;
                    if (ImGui::Selectable(item_label.c_str(), is_sel)) {
                        target_uuid = *cand_uuid;
                        changed = true;
                    }
                }
                ImGui::EndCombo();
            }
        };

        ui_kit_.section_header(EditorIcon::cube, "Nav Obstacle");
        if (const auto attached_obs = scene.nav_obstacle(selected_node_)) {
            NavObstacleComponent edited_obs = attached_obs->get();
            bool obs_changed = false;
            bool remove_obs_requested = false;
            using ShapeT = decltype(edited_obs.shape);
            if (ui_kit_.begin_property_grid("NavObstacleProperties")) {
                ui_kit_.property_row("Enabled");
                obs_changed |= ImGui::Checkbox(
                    "##NavObsEnabled", &edited_obs.enabled);

                ui_kit_.property_row("Block Nav");
                obs_changed |= ImGui::Checkbox(
                    "##NavObsBlock", &edited_obs.block_navigation);

                ui_kit_.property_row("Shape");
                if (ImGui::BeginCombo(
                        "##NavObsShapeCombo",
                        to_token(edited_obs.shape).data())) {
                    for (const ShapeT s : {ShapeT::box, ShapeT::cylinder}) {
                        const bool is_sel = edited_obs.shape == s;
                        if (ImGui::Selectable(to_token(s).data(), is_sel)) {
                            edited_obs.shape = s;
                            obs_changed = true;
                        }
                    }
                    ImGui::EndCombo();
                }

                ui_kit_.property_row("Center Offset");
                obs_changed |= ImGui::DragFloat3(
                    "##NavObsCenter",
                    &edited_obs.center_offset.x,
                    0.05F,
                    -maximum_collider_offset,
                    maximum_collider_offset,
                    "%.2f");

                if (edited_obs.shape == ShapeT::box) {
                    ui_kit_.property_row("Half Extents");
                    obs_changed |= ImGui::DragFloat3(
                        "##NavObsExtents",
                        &edited_obs.half_extents.x,
                        0.05F,
                        minimum_collider_dimension,
                        maximum_collider_dimension,
                        "%.2f");
                } else {
                    ui_kit_.property_row("Radius");
                    obs_changed |= ImGui::DragFloat(
                        "##NavObsRadius",
                        &edited_obs.radius,
                        0.05F,
                        minimum_collider_dimension,
                        maximum_collider_dimension,
                        "%.2f");

                    ui_kit_.property_row("Height");
                    obs_changed |= ImGui::DragFloat(
                        "##NavObsHeight",
                        &edited_obs.height,
                        0.05F,
                        minimum_collider_dimension,
                        maximum_collider_dimension,
                        "%.2f");
                }

                ui_kit_.property_row("Margin");
                obs_changed |= ImGui::DragFloat(
                    "##NavObsMargin",
                    &edited_obs.margin,
                    0.02F,
                    0.0F,
                    10.0F,
                    "%.2f");

                ui_kit_.property_row("Cost Penalty");
                obs_changed |= ImGui::DragFloat(
                    "##NavObsPenalty",
                    &edited_obs.cost_penalty,
                    0.1F,
                    1.0F,
                    100.0F,
                    "%.2f");

                ui_kit_.property_row("Component");
                if (ImGui::SmallButton("Remove Nav Obstacle")) {
                    remove_obs_requested = true;
                }
                ui_kit_.end_property_grid();
            }

            if (remove_obs_requested) {
                if (inspector_edit_snapshot_) {
                    push_undo_snapshot(std::move(*inspector_edit_snapshot_));
                    inspector_edit_snapshot_.reset();
                }
                checkpoint_scene(scene);
                static_cast<void>(scene.remove_nav_obstacle(selected_node_));
            } else if (obs_changed) {
                edited_obs = sanitize_nav_obstacle_component(edited_obs);
                if (!inspector_edit_snapshot_) {
                    inspector_edit_snapshot_ = scene;
                    if (auto previous =
                            inspector_edit_snapshot_->node(selected_node_)) {
                        previous->get() = node_before_edit;
                    }
                }
                static_cast<void>(scene.set_nav_obstacle(selected_node_, edited_obs));
            }
        } else {
            if (ui_kit_.action_button(
                    "AddNavObstacleButton",
                    EditorIcon::add,
                    "Add Nav Obstacle",
                    EditorButtonStyle::secondary,
                    editable)) {
                if (inspector_edit_snapshot_) {
                    push_undo_snapshot(std::move(*inspector_edit_snapshot_));
                    inspector_edit_snapshot_.reset();
                }
                checkpoint_scene(scene);
                static_cast<void>(
                    scene.set_nav_obstacle(selected_node_, NavObstacleComponent{}));
            }
        }

        ui_kit_.section_header(EditorIcon::environment, "Off-Mesh Link");
        if (const auto attached_link = scene.off_mesh_link(selected_node_)) {
            OffMeshLinkComponent edited_link = attached_link->get();
            bool link_changed = false;
            bool remove_link_requested = false;
            using TravT = decltype(edited_link.traversal_kind);
            if (ui_kit_.begin_property_grid("OffMeshLinkProperties")) {
                ui_kit_.property_row("Enabled");
                link_changed |= ImGui::Checkbox(
                    "##OffLinkEnabled", &edited_link.enabled);

                ui_kit_.property_row("Bidirectional");
                link_changed |= ImGui::Checkbox(
                    "##OffLinkBidir", &edited_link.bidirectional);

                ui_kit_.property_row("Traversal Kind");
                if (ImGui::BeginCombo(
                        "##OffLinkKindCombo",
                        to_token(edited_link.traversal_kind).data())) {
                    for (const TravT k : {
                             TravT::jump,
                             TravT::drop,
                             TravT::climb,
                             TravT::teleport}) {
                        const bool is_sel = edited_link.traversal_kind == k;
                        if (ImGui::Selectable(to_token(k).data(), is_sel)) {
                            edited_link.traversal_kind = k;
                            link_changed = true;
                        }
                    }
                    ImGui::EndCombo();
                }

                ui_kit_.property_row("Start Offset");
                link_changed |= ImGui::DragFloat3(
                    "##OffLinkStart",
                    &edited_link.start_offset.x,
                    0.05F,
                    -1000.0F,
                    1000.0F,
                    "%.2f");

                ui_kit_.property_row("End Offset");
                link_changed |= ImGui::DragFloat3(
                    "##OffLinkEnd",
                    &edited_link.end_offset.x,
                    0.05F,
                    -1000.0F,
                    1000.0F,
                    "%.2f");

                ui_kit_.property_row("Target Node");
                draw_uuid_target_combo(
                    "##OffLinkTargetCombo",
                    edited_link.target_node_uuid,
                    link_changed);

                ui_kit_.property_row("Radius");
                link_changed |= ImGui::DragFloat(
                    "##OffLinkRadius",
                    &edited_link.radius,
                    0.05F,
                    0.1F,
                    20.0F,
                    "%.2f");

                ui_kit_.property_row("Cost Mult");
                link_changed |= ImGui::DragFloat(
                    "##OffLinkCost",
                    &edited_link.cost_multiplier,
                    0.05F,
                    0.1F,
                    100.0F,
                    "%.2f");

                ui_kit_.property_row("Jump Height");
                link_changed |= ImGui::DragFloat(
                    "##OffLinkJumpH",
                    &edited_link.jump_height,
                    0.05F,
                    0.0F,
                    25.0F,
                    "%.2f");

                ui_kit_.property_row("Speed");
                link_changed |= ImGui::DragFloat(
                    "##OffLinkSpeed",
                    &edited_link.traversal_speed,
                    0.1F,
                    0.25F,
                    50.0F,
                    "%.2f");

                ui_kit_.property_row("Component");
                if (ImGui::SmallButton("Remove Off-Mesh Link")) {
                    remove_link_requested = true;
                }
                ui_kit_.end_property_grid();
            }

            if (remove_link_requested) {
                if (inspector_edit_snapshot_) {
                    push_undo_snapshot(std::move(*inspector_edit_snapshot_));
                    inspector_edit_snapshot_.reset();
                }
                checkpoint_scene(scene);
                static_cast<void>(scene.remove_off_mesh_link(selected_node_));
            } else if (link_changed) {
                edited_link = sanitize_off_mesh_link_component(edited_link);
                if (!inspector_edit_snapshot_) {
                    inspector_edit_snapshot_ = scene;
                    if (auto previous =
                            inspector_edit_snapshot_->node(selected_node_)) {
                        previous->get() = node_before_edit;
                    }
                }
                static_cast<void>(scene.set_off_mesh_link(selected_node_, edited_link));
            }
        } else {
            if (ui_kit_.action_button(
                    "AddOffMeshLinkButton",
                    EditorIcon::add,
                    "Add Off-Mesh Link",
                    EditorButtonStyle::secondary,
                    editable)) {
                if (inspector_edit_snapshot_) {
                    push_undo_snapshot(std::move(*inspector_edit_snapshot_));
                    inspector_edit_snapshot_.reset();
                }
                checkpoint_scene(scene);
                static_cast<void>(
                    scene.set_off_mesh_link(selected_node_, OffMeshLinkComponent{}));
            }
        }

        ui_kit_.section_header(EditorIcon::eye, "NPC AI");
        if (const auto attached_npc = scene.npc_ai(selected_node_)) {
            NpcAiComponent edited_npc = attached_npc->get();
            bool npc_changed = false;
            bool remove_npc_requested = false;
            using ModeT = decltype(edited_npc.mode);
            if (ui_kit_.begin_property_grid("NpcAiProperties")) {
                ui_kit_.property_row("Enabled");
                npc_changed |= ImGui::Checkbox(
                    "##NpcAiEnabled", &edited_npc.enabled);

                ui_kit_.property_row("Mode");
                if (ImGui::BeginCombo(
                        "##NpcAiModeCombo",
                        to_token(edited_npc.mode).data())) {
                    for (const ModeT m : {ModeT::fsm, ModeT::behavior_tree}) {
                        const bool is_sel = edited_npc.mode == m;
                        if (ImGui::Selectable(to_token(m).data(), is_sel)) {
                            edited_npc.mode = m;
                            npc_changed = true;
                        }
                    }
                    ImGui::EndCombo();
                }

                ui_kit_.property_row("Behavior Tree");
                std::array<char, 256U> bt_buf{};
                const std::string_view bt_view =
                    edited_npc.behavior_tree_path_view();
                const std::size_t bt_copy =
                    std::min(bt_view.size(), bt_buf.size() - 1U);
                std::memcpy(bt_buf.data(), bt_view.data(), bt_copy);
                if (ImGui::InputTextWithHint(
                        "##NpcAiBtPath",
                        "ai/tactical.nanebt.json",
                        bt_buf.data(),
                        bt_buf.size())) {
                    if (edited_npc.set_behavior_tree_path(
                            std::string_view(bt_buf.data()))) {
                        npc_changed = true;
                    }
                }
                if (ImGui::BeginDragDropTarget()) {
                    if (const ImGuiPayload* payload =
                            ImGui::AcceptDragDropPayload("NANE_ASSET_PATH");
                        payload != nullptr &&
                        payload->Data != nullptr &&
                        payload->DataSize > 1) {
                        const auto* bytes =
                            static_cast<const char*>(payload->Data);
                        const std::size_t sz =
                            static_cast<std::size_t>(payload->DataSize);
                        if (bytes[sz - 1U] == '\0') {
                            const std::string_view dropped{bytes, sz - 1U};
                            if (edited_npc.set_behavior_tree_path(dropped)) {
                                npc_changed = true;
                            }
                        }
                    }
                    ImGui::EndDragDropTarget();
                }
                if (selected_asset_ &&
                    selected_asset_->kind == AssetEntryKind::behavior_tree &&
                    valid_behavior_tree_relative_path(
                        selected_asset_->relative_display)) {
                    ui_kit_.property_row("Assign BT");
                    if (ImGui::SmallButton("Use selected .nanebt.json")) {
                        if (edited_npc.set_behavior_tree_path(
                                selected_asset_->relative_display)) {
                            npc_changed = true;
                        }
                    }
                }

                ui_kit_.property_row("Target Node");
                draw_uuid_target_combo(
                    "##NpcAiTargetCombo",
                    edited_npc.target_node_uuid,
                    npc_changed);

                ui_kit_.property_row("Patrol Enabled");
                npc_changed |= ImGui::Checkbox(
                    "##NpcAiPatrolEnabled", &edited_npc.patrol_enabled);

                ui_kit_.property_row("Patrol Spline");
                {
                    std::string sp_preview = "(Point A/B)";
                    if (edited_npc.patrol_spline_uuid) {
                        const SceneNodeId sp_id =
                            scene.find_by_uuid(edited_npc.patrol_spline_uuid);
                        if (const auto nr = scene.node(sp_id)) {
                            sp_preview = nr->get().name + " [" +
                                format_scene_uuid(edited_npc.patrol_spline_uuid)
                                    .substr(0U, 8U) +
                                "]";
                        } else {
                            sp_preview = format_scene_uuid(
                                edited_npc.patrol_spline_uuid);
                        }
                    }
                    if (ImGui::BeginCombo(
                            "##NpcAiPatrolSplineCombo", sp_preview.c_str())) {
                        if (ImGui::Selectable(
                                "(Point A/B)", !edited_npc.patrol_spline_uuid)) {
                            edited_npc.patrol_spline_uuid = {};
                            npc_changed = true;
                        }
                        for (const SceneNodeId sp_id :
                             scene.splines().owners()) {
                            const auto nr = scene.node(sp_id);
                            const auto sp_uuid = scene.uuid(sp_id);
                            if (!nr || !sp_uuid) {
                                continue;
                            }
                            const std::string item_label = nr->get().name +
                                " [" +
                                format_scene_uuid(*sp_uuid).substr(0U, 8U) +
                                "]";
                            const bool is_sel =
                                edited_npc.patrol_spline_uuid == *sp_uuid;
                            if (ImGui::Selectable(item_label.c_str(), is_sel)) {
                                edited_npc.patrol_spline_uuid = *sp_uuid;
                                npc_changed = true;
                            }
                        }
                        ImGui::EndCombo();
                    }
                }

                ui_kit_.property_row("Patrol Point A");
                npc_changed |= ImGui::DragFloat3(
                    "##NpcAiPatrolA", &edited_npc.patrol_point_a.x, 0.1F, -5000.0F, 5000.0F, "%.2f");

                ui_kit_.property_row("Patrol Point B");
                npc_changed |= ImGui::DragFloat3(
                    "##NpcAiPatrolB", &edited_npc.patrol_point_b.x, 0.1F, -5000.0F, 5000.0F, "%.2f");

                ui_kit_.property_row("Walk Speed");
                npc_changed |= ImGui::DragFloat(
                    "##NpcAiWalkSpeed", &edited_npc.walk_speed, 0.05F, 0.1F, 30.0F, "%.2f");

                ui_kit_.property_row("Run Speed");
                npc_changed |= ImGui::DragFloat(
                    "##NpcAiRunSpeed", &edited_npc.run_speed, 0.05F, edited_npc.walk_speed, 40.0F, "%.2f");

                ui_kit_.property_row("Agent Radius");
                npc_changed |= ImGui::DragFloat(
                    "##NpcAiRadius", &edited_npc.agent_radius, 0.02F, 0.1F, 5.0F, "%.2f");

                ui_kit_.property_row("Agent Height");
                npc_changed |= ImGui::DragFloat(
                    "##NpcAiHeight", &edited_npc.agent_height, 0.05F, 0.25F, 10.0F, "%.2f");

                ui_kit_.property_row("Stopping Dist");
                npc_changed |= ImGui::DragFloat(
                    "##NpcAiStopDist", &edited_npc.stopping_distance, 0.05F, 0.1F, 20.0F, "%.2f");

                ui_kit_.property_row("Off-Mesh Links");
                npc_changed |= ImGui::Checkbox(
                    "##NpcAiOffMesh", &edited_npc.can_traverse_off_mesh_links);

                ui_kit_.property_row("Sight Range");
                npc_changed |= ImGui::DragFloat(
                    "##NpcAiSightRange", &edited_npc.sight_range, 0.25F, 0.5F, 500.0F, "%.1f m");

                ui_kit_.property_row("Sight FOV (deg)");
                npc_changed |= ImGui::DragFloat(
                    "##NpcAiSightFov", &edited_npc.sight_fov_degrees, 1.0F, 5.0F, 360.0F, "%.0f deg");

                ui_kit_.property_row("Eye Height");
                npc_changed |= ImGui::DragFloat(
                    "##NpcAiEyeHeight", &edited_npc.eye_height, 0.05F, 0.1F, 8.0F, "%.2f m");

                ui_kit_.property_row("Lose Sight (s)");
                npc_changed |= ImGui::DragFloat(
                    "##NpcAiLoseSight", &edited_npc.lose_sight_seconds, 0.1F, 0.1F, 120.0F, "%.1f s");

                ui_kit_.property_row("Hearing Range");
                npc_changed |= ImGui::DragFloat(
                    "##NpcAiHearRange", &edited_npc.hearing_range, 0.25F, 0.0F, 500.0F, "%.1f m");

                ui_kit_.property_row("Hearing Thr");
                npc_changed |= ImGui::DragFloat(
                    "##NpcAiHearThr", &edited_npc.hearing_threshold, 0.02F, 0.0F, 10.0F, "%.2f");

                ui_kit_.property_row("Attack Range");
                npc_changed |= ImGui::DragFloat(
                    "##NpcAiAtkRange", &edited_npc.attack_range, 0.05F, 0.2F, 100.0F, "%.2f m");

                ui_kit_.property_row("Attack Damage");
                npc_changed |= ImGui::DragFloat(
                    "##NpcAiAtkDmg", &edited_npc.attack_damage, 0.5F, 0.0F, 1000.0F, "%.1f");

                ui_kit_.property_row("Attack Cooldown");
                npc_changed |= ImGui::DragFloat(
                    "##NpcAiAtkCd", &edited_npc.attack_cooldown, 0.05F, 0.05F, 60.0F, "%.2f s");

                ui_kit_.property_row("Flee HP Frac");
                npc_changed |= ImGui::SliderFloat(
                    "##NpcAiFleeFrac",
                    &edited_npc.flee_health_fraction,
                    0.0F,
                    1.0F,
                    "%.2f",
                    ImGuiSliderFlags_AlwaysClamp);

                const auto edit_clip = [&](const char* const row_label,
                                           const char* const input_id,
                                           const std::string_view current,
                                           auto&& setter) {
                    ui_kit_.property_row(row_label);
                    std::array<char, 80U> buf{};
                    const std::size_t n = std::min(current.size(), buf.size() - 1U);
                    std::memcpy(buf.data(), current.data(), n);
                    if (ImGui::InputText(input_id, buf.data(), buf.size())) {
                        if (setter(std::string_view(buf.data()))) {
                            npc_changed = true;
                        }
                    }
                };
                edit_clip("Idle Clip", "##NpcClipIdle", edited_npc.idle_clip_view(),
                          [&](const std::string_view s) { return edited_npc.set_idle_clip(s); });
                edit_clip("Walk Clip", "##NpcClipWalk", edited_npc.walk_clip_view(),
                          [&](const std::string_view s) { return edited_npc.set_walk_clip(s); });
                edit_clip("Run Clip", "##NpcClipRun", edited_npc.run_clip_view(),
                          [&](const std::string_view s) { return edited_npc.set_run_clip(s); });
                edit_clip("Jump Clip", "##NpcClipJump", edited_npc.jump_clip_view(),
                          [&](const std::string_view s) { return edited_npc.set_jump_clip(s); });
                edit_clip("Attack Clip", "##NpcClipAtk", edited_npc.attack_clip_view(),
                          [&](const std::string_view s) { return edited_npc.set_attack_clip(s); });

                if (play_state_ != EditorPlayState::edit &&
                    gameplay_session_ != nullptr) {
                    if (const auto* const agent =
                            gameplay_session_->npc_ai().find_agent(selected_node_)) {
                        const auto fsm_name = [](const NpcFsmState s) noexcept -> const char* {
                            switch (s) {
                            case NpcFsmState::idle: return "idle";
                            case NpcFsmState::patrol: return "patrol";
                            case NpcFsmState::investigate_noise: return "investigate_noise";
                            case NpcFsmState::search_last_known: return "search_last_known";
                            case NpcFsmState::chase: return "chase";
                            case NpcFsmState::attack: return "attack";
                            case NpcFsmState::flee: return "flee";
                            case NpcFsmState::return_home: return "return_home";
                            case NpcFsmState::traverse_off_mesh_link: return "traverse_off_mesh_link";
                            case NpcFsmState::dead: return "dead";
                            default: return "unknown";
                            }
                        };
                        ui_kit_.property_row("Runtime State");
                        ImGui::TextUnformatted(fsm_name(agent->state));
                        ui_kit_.property_row("Runtime HP");
                        ImGui::Text("%.1f / %.1f", agent->health, agent->max_health);
                        ui_kit_.property_row("Perception");
                        ImGui::Text(
                            "%s | %u wps | %s",
                            agent->perception.can_see_target ? "Sees target" : "Clear",
                            agent->current_path.waypoint_count,
                            agent->active_clip[0] != '\0' ? agent->active_clip.data() : "-");
                    }
                }

                ui_kit_.property_row("Component");
                if (ImGui::SmallButton("Remove NPC AI")) {
                    remove_npc_requested = true;
                }
                ui_kit_.end_property_grid();
            }

            if (remove_npc_requested) {
                if (inspector_edit_snapshot_) {
                    push_undo_snapshot(std::move(*inspector_edit_snapshot_));
                    inspector_edit_snapshot_.reset();
                }
                checkpoint_scene(scene);
                static_cast<void>(scene.remove_npc_ai(selected_node_));
            } else if (npc_changed) {
                edited_npc = sanitize_npc_ai_component(edited_npc);
                if (!inspector_edit_snapshot_) {
                    inspector_edit_snapshot_ = scene;
                    if (auto previous =
                            inspector_edit_snapshot_->node(selected_node_)) {
                        previous->get() = node_before_edit;
                    }
                }
                static_cast<void>(scene.set_npc_ai(selected_node_, edited_npc));
            }
        } else {
            if (ui_kit_.action_button(
                    "AddNpcAiButton",
                    EditorIcon::add,
                    "Add NPC AI",
                    EditorButtonStyle::secondary,
                    editable)) {
                if (inspector_edit_snapshot_) {
                    push_undo_snapshot(std::move(*inspector_edit_snapshot_));
                    inspector_edit_snapshot_.reset();
                }
                checkpoint_scene(scene);
                static_cast<void>(
                    scene.set_npc_ai(selected_node_, NpcAiComponent{}));
            }
        }
    }
    if (page == Page::object) {
        ui_kit_.section_header(EditorIcon::model, "Prefab");
        const SceneNodeId enclosing_root =
            scene.enclosing_prefab_root(selected_node_);
        if (enclosing_root) {
            if (const auto inst = scene.prefab_instance(enclosing_root)) {
                ImGui::TextWrapped(
                    "Source: %s", inst->get().prefab_path.data());
            }
            if (ui_kit_.action_button(
                    "UnpackPrefabButton",
                    EditorIcon::revert,
                    "Unpack Prefab",
                    EditorButtonStyle::secondary,
                    editable)) {
                if (inspector_edit_snapshot_) {
                    push_undo_snapshot(std::move(*inspector_edit_snapshot_));
                    inspector_edit_snapshot_.reset();
                }
                checkpoint_scene(scene);
                static_cast<void>(
                    scene.unpack_prefab_instance(enclosing_root));
                scene_file_status_ = "Unpacked prefab instance.";
            }
            ImGui::SameLine();
        }
        if (ui_kit_.action_button(
                "SaveNodeAsPrefabButton",
                EditorIcon::save,
                "Save as Prefab",
                EditorButtonStyle::secondary,
                editable && asset_import_enabled_)) {
            if (inspector_edit_snapshot_) {
                push_undo_snapshot(std::move(*inspector_edit_snapshot_));
                inspector_edit_snapshot_.reset();
            }
            std::string saved_path;
            std::string prefab_error;
            if (!save_node_as_prefab(
                    scene,
                    selected_node_,
                    {},
                    true,
                    true,
                    saved_path,
                    prefab_error)) {
                asset_error_ = std::move(prefab_error);
            }
        }
    }
    if (changed && !inspector_edit_snapshot_) {
        inspector_edit_snapshot_ = scene;
        if (auto previous =
                inspector_edit_snapshot_->node(selected_node_)) {
            previous->get() = node_before_edit;
        }
    }
    if (changed) {
        constexpr float minimum_scale = 0.0001F;
        node.transform.scale.x =
            std::max(node.transform.scale.x, minimum_scale);
        node.transform.scale.y =
            std::max(node.transform.scale.y, minimum_scale);
        node.transform.scale.z =
            std::max(node.transform.scale.z, minimum_scale);
        node.material =
            sanitize_pbr_material(node.material);
        node.light.color = glm::clamp(
            node.light.color, glm::vec3(0.0F), glm::vec3(1.0F));
        node.light.intensity_candela = std::clamp(
            node.light.intensity_candela, 0.0F, 1'000'000.0F);
        node.light.range = std::clamp(node.light.range, 0.05F, 1'000.0F);
        if (node.kind == SceneNodeKind::spot_light) {
            node.light.inner_cone_degrees = std::clamp(
                node.light.inner_cone_degrees, 0.0F, 89.9F);
            node.light.outer_cone_degrees = std::clamp(
                node.light.outer_cone_degrees,
                node.light.inner_cone_degrees + 0.1F,
                90.0F);
        }
        scene.mark_content_changed();
    }
    if (inspector_edit_snapshot_ && !ImGui::IsAnyItemActive()) {
        push_undo_snapshot(std::move(*inspector_edit_snapshot_));
        inspector_edit_snapshot_.reset();
    }
    ImGui::EndDisabled();
    if (!editable) {
        ui_kit_.badge(
            "AUTHORING LOCKED DURING PLAY",
            EditorTone::warning);
    }
    ImGui::End();
}

namespace {

void draw_collider_wireframe(
    ImDrawList* const draw_list,
    const SceneDocument& scene,
    const Renderer& renderer,
    const SceneNodeId node_id,
    const glm::mat4& view_projection,
    const ImVec2 image_minimum,
    const float image_width,
    const float image_height) noexcept {
    if (draw_list == nullptr || !scene.valid(node_id)) {
        return;
    }
    const auto attached = scene.collider(node_id);
    if (!attached || !attached->get().enabled) {
        return;
    }
    const auto node_opt = scene.node(node_id);
    const auto world_opt = scene_world_matrix(scene, node_id);
    if (!node_opt || !world_opt) {
        return;
    }
    const ColliderComponent& col = attached->get();
    const SceneNodeKind kind = node_opt->get().kind;
    const glm::mat4& world = *world_opt;

    const ImU32 wire_color = col.is_trigger
        ? IM_COL32(255, 204, 64, 230)
        : IM_COL32(72, 232, 128, 230);

    const auto project_point = [&](const glm::vec3 world_pt,
                                   ImVec2& out) noexcept -> bool {
        const glm::vec4 clip = view_projection * glm::vec4(world_pt, 1.0F);
        if (!std::isfinite(clip.w) || clip.w <= 0.01F) {
            return false;
        }
        const glm::vec3 ndc = glm::vec3(clip) / clip.w;
        out = ImVec2{
            image_minimum.x + (ndc.x * 0.5F + 0.5F) * image_width,
            image_minimum.y + (0.5F - ndc.y * 0.5F) * image_height,
        };
        return true;
    };

    const auto draw_segment = [&](const glm::vec3 a,
                                  const glm::vec3 b) noexcept {
        ImVec2 sa{};
        ImVec2 sb{};
        if (project_point(a, sa) && project_point(b, sb)) {
            draw_list->AddLine(sa, sb, wire_color, 1.75F);
        }
    };

    const glm::vec3 c0(world[0]);
    const glm::vec3 c1(world[1]);
    const glm::vec3 c2(world[2]);
    const glm::vec3 sx_sy_sz{
        glm::length(c0),
        glm::length(c1),
        glm::length(c2),
    };
    if (sx_sy_sz.x <= 1.0e-4F ||
        sx_sy_sz.y <= 1.0e-4F ||
        sx_sy_sz.z <= 1.0e-4F) {
        return;
    }
    const glm::vec3 ax0 = c0 / sx_sy_sz.x;
    const glm::vec3 ax1 = c1 / sx_sy_sz.y;
    const glm::vec3 ax2 = c2 / sx_sy_sz.z;
    const glm::vec3 center =
        glm::vec3(world[3]) +
        c0 * col.center_offset.x +
        c1 * col.center_offset.y +
        c2 * col.center_offset.z;

    const auto draw_obb = [&](const glm::vec3 c,
                              const glm::vec3 u0,
                              const glm::vec3 u1,
                              const glm::vec3 u2,
                              const glm::vec3 ext) noexcept {
        std::array<glm::vec3, 8> corners{};
        for (int idx = 0; idx < 8; ++idx) {
            const float sx = (idx & 1) != 0 ? 1.0F : -1.0F;
            const float sy = (idx & 2) != 0 ? 1.0F : -1.0F;
            const float sz = (idx & 4) != 0 ? 1.0F : -1.0F;
            corners[static_cast<std::size_t>(idx)] =
                c + u0 * (sx * ext.x) + u1 * (sy * ext.y) + u2 * (sz * ext.z);
        }
        constexpr std::array<std::pair<std::size_t, std::size_t>, 12> edges{{
            {0U, 1U}, {2U, 3U}, {4U, 5U}, {6U, 7U},
            {0U, 2U}, {1U, 3U}, {4U, 6U}, {5U, 7U},
            {0U, 4U}, {1U, 5U}, {2U, 6U}, {3U, 7U},
        }};
        for (const auto [i0, i1] : edges) {
            draw_segment(corners[i0], corners[i1]);
        }
    };

    constexpr int ring_segments = 24;
    constexpr float two_pi = 6.28318530718F;
    const auto draw_circle = [&](const glm::vec3 ring_center,
                                 const glm::vec3 u,
                                 const glm::vec3 v,
                                 const float r) noexcept {
        for (int s = 0; s < ring_segments; ++s) {
            const float a0 =
                two_pi * static_cast<float>(s) / static_cast<float>(ring_segments);
            const float a1 =
                two_pi * static_cast<float>(s + 1) / static_cast<float>(ring_segments);
            draw_segment(
                ring_center + (u * std::cos(a0) + v * std::sin(a0)) * r,
                ring_center + (u * std::cos(a1) + v * std::sin(a1)) * r);
        }
    };

    if (col.shape == ColliderShape::sphere) {
        const float r = col.radius *
            std::max({sx_sy_sz.x, sx_sy_sz.y, sx_sy_sz.z});
        draw_circle(center, ax0, ax1, r);
        draw_circle(center, ax0, ax2, r);
        draw_circle(center, ax1, ax2, r);
        return;
    }

    if (col.shape == ColliderShape::capsule) {
        const float r = col.radius * std::max(sx_sy_sz.x, sx_sy_sz.z);
        const float hh = col.half_height * sx_sy_sz.y;
        const glm::vec3 top = center + ax1 * hh;
        const glm::vec3 bot = center - ax1 * hh;
        draw_circle(top, ax0, ax2, r);
        draw_circle(bot, ax0, ax2, r);
        draw_segment(top + ax0 * r, bot + ax0 * r);
        draw_segment(top - ax0 * r, bot - ax0 * r);
        draw_segment(top + ax2 * r, bot + ax2 * r);
        draw_segment(top - ax2 * r, bot - ax2 * r);
        return;
    }

    if (kind == SceneNodeKind::model) {
        const CookedModelCollision* const cooked =
            renderer.editor_model_collision(node_opt->get().asset_path);
        const glm::vec3 world_offset =
            c0 * col.center_offset.x +
            c1 * col.center_offset.y +
            c2 * col.center_offset.z;

        if (col.shape == ColliderShape::triangle_mesh &&
            cooked != nullptr &&
            cooked->triangle_indices.size() >= 3U) {
            const std::size_t tri_count =
                cooked->triangle_indices.size() / 3U;
            constexpr std::size_t max_drawn_tris = 256U;
            const std::size_t stride =
                std::max<std::size_t>(1U, tri_count / max_drawn_tris);
            for (std::size_t t = 0U; t < tri_count; t += stride) {
                const auto i0 = cooked->triangle_indices[t * 3U + 0U];
                const auto i1 = cooked->triangle_indices[t * 3U + 1U];
                const auto i2 = cooked->triangle_indices[t * 3U + 2U];
                if (i0 >= cooked->triangle_positions.size() ||
                    i1 >= cooked->triangle_positions.size() ||
                    i2 >= cooked->triangle_positions.size()) {
                    continue;
                }
                const auto xf = [&](const std::array<float, 3>& p) noexcept {
                    return glm::vec3(
                               world * glm::vec4(p[0], p[1], p[2], 1.0F)) +
                           world_offset;
                };
                const glm::vec3 v0 = xf(cooked->triangle_positions[i0]);
                const glm::vec3 v1 = xf(cooked->triangle_positions[i1]);
                const glm::vec3 v2 = xf(cooked->triangle_positions[i2]);
                draw_segment(v0, v1);
                draw_segment(v1, v2);
                draw_segment(v2, v0);
            }
            return;
        }

        if (col.shape == ColliderShape::convex_hull &&
            cooked != nullptr &&
            cooked->convex_hull_vertices.size() >= 4U) {
            const std::size_t n = cooked->convex_hull_vertices.size();
            for (std::size_t i = 0U; i < n; ++i) {
                const auto& pa = cooked->convex_hull_vertices[i];
                const auto& pb = cooked->convex_hull_vertices[(i + 1U) % n];
                const glm::vec3 wa =
                    glm::vec3(world * glm::vec4(pa[0], pa[1], pa[2], 1.0F)) +
                    world_offset;
                const glm::vec3 wb =
                    glm::vec3(world * glm::vec4(pb[0], pb[1], pb[2], 1.0F)) +
                    world_offset;
                draw_segment(wa, wb);
            }
            const glm::vec3 lc{
                cooked->local_bounds.center[0],
                cooked->local_bounds.center[1],
                cooked->local_bounds.center[2],
            };
            const glm::vec3 le{
                cooked->local_bounds.half_extents[0],
                cooked->local_bounds.half_extents[1],
                cooked->local_bounds.half_extents[2],
            };
            draw_obb(
                glm::vec3(world * glm::vec4(lc, 1.0F)) + world_offset,
                ax0,
                ax1,
                ax2,
                le * sx_sy_sz);
            return;
        }

        if (col.shape == ColliderShape::auto_bounds) {
            if (cooked != nullptr && !cooked->submesh_boxes.empty()) {
                for (const CookedCollisionBox& sb : cooked->submesh_boxes) {
                    const glm::vec3 lc{sb.center[0], sb.center[1], sb.center[2]};
                    const glm::vec3 le{
                        sb.half_extents[0],
                        sb.half_extents[1],
                        sb.half_extents[2],
                    };
                    draw_obb(
                        glm::vec3(world * glm::vec4(lc, 1.0F)) + world_offset,
                        ax0,
                        ax1,
                        ax2,
                        le * sx_sy_sz);
                }
                return;
            }
            if (const auto bounds = renderer.editor_node_bounds(node_id)) {
                draw_obb(
                    bounds->center + world_offset,
                    glm::vec3(1.0F, 0.0F, 0.0F),
                    glm::vec3(0.0F, 1.0F, 0.0F),
                    glm::vec3(0.0F, 0.0F, 1.0F),
                    bounds->extent);
                return;
            }
        }
    }

    if (col.shape == ColliderShape::auto_bounds &&
        kind == SceneNodeKind::ground) {
        draw_obb(
            center - ax1 * 0.25F,
            ax0,
            ax1,
            ax2,
            glm::vec3(sx_sy_sz.x, 0.25F, sx_sy_sz.z));
        return;
    }

    const glm::vec3 local_ext =
        (col.shape == ColliderShape::auto_bounds && kind == SceneNodeKind::cube)
            ? glm::vec3(1.0F)
            : col.half_extents;
    draw_obb(center, ax0, ax1, ax2, local_ext * sx_sy_sz);
}

void draw_audio_wireframe(
    ImDrawList* const draw_list,
    const SceneDocument& scene,
    const SceneNodeId node_id,
    const glm::mat4& view_projection,
    const ImVec2 image_minimum,
    const float image_width,
    const float image_height) noexcept {
    if (draw_list == nullptr || !scene.valid(node_id)) {
        return;
    }
    const auto world_opt = scene_world_matrix(scene, node_id);
    if (!world_opt) {
        return;
    }
    const glm::mat4& world = *world_opt;
    const glm::vec3 center = glm::vec3(world[3]);

    const auto project_point = [&](const glm::vec3 world_pt,
                                   ImVec2& out) noexcept -> bool {
        const glm::vec4 clip = view_projection * glm::vec4(world_pt, 1.0F);
        if (!std::isfinite(clip.w) || clip.w <= 0.01F) {
            return false;
        }
        const glm::vec3 ndc = glm::vec3(clip) / clip.w;
        out = ImVec2{
            image_minimum.x + (ndc.x * 0.5F + 0.5F) * image_width,
            image_minimum.y + (0.5F - ndc.y * 0.5F) * image_height,
        };
        return true;
    };

    const auto draw_segment = [&](const glm::vec3 a,
                                  const glm::vec3 b,
                                  const ImU32 color) noexcept {
        ImVec2 sa{};
        ImVec2 sb{};
        if (project_point(a, sa) && project_point(b, sb)) {
            draw_list->AddLine(sa, sb, color, 1.5F);
        }
    };

    constexpr int ring_segments = 24;
    constexpr float two_pi = 6.28318530718F;
    const auto draw_sphere = [&](const float r, const ImU32 color) noexcept {
        if (r <= 1.0e-3F) {
            return;
        }
        const auto draw_circle = [&](const glm::vec3 u,
                                     const glm::vec3 v) noexcept {
            for (int s = 0; s < ring_segments; ++s) {
                const float a0 = two_pi * static_cast<float>(s) /
                    static_cast<float>(ring_segments);
                const float a1 = two_pi * static_cast<float>(s + 1) /
                    static_cast<float>(ring_segments);
                draw_segment(
                    center + (u * std::cos(a0) + v * std::sin(a0)) * r,
                    center + (u * std::cos(a1) + v * std::sin(a1)) * r,
                    color);
            }
        };
        draw_circle(glm::vec3(1.0F, 0.0F, 0.0F), glm::vec3(0.0F, 1.0F, 0.0F));
        draw_circle(glm::vec3(1.0F, 0.0F, 0.0F), glm::vec3(0.0F, 0.0F, 1.0F));
        draw_circle(glm::vec3(0.0F, 1.0F, 0.0F), glm::vec3(0.0F, 0.0F, 1.0F));
    };

    if (const auto src_opt = scene.audio_source(node_id);
        src_opt && src_opt->get().enabled && src_opt->get().spatial) {
        const AudioSourceComponent& src = src_opt->get();
        draw_sphere(src.min_distance, IM_COL32(72, 212, 255, 225));
        draw_sphere(src.max_distance, IM_COL32(52, 148, 224, 150));
        if (src.outer_cone_degrees < 359.9F) {
            glm::vec3 fwd = -glm::vec3(world[2]);
            const float len_sq = glm::dot(fwd, fwd);
            fwd = len_sq > 1.0e-6F
                ? (fwd / std::sqrt(len_sq))
                : glm::vec3(0.0F, 0.0F, -1.0F);
            const glm::vec3 ref = std::abs(fwd.y) < 0.95F
                ? glm::vec3(0.0F, 1.0F, 0.0F)
                : glm::vec3(1.0F, 0.0F, 0.0F);
            const glm::vec3 right = glm::normalize(glm::cross(fwd, ref));
            const glm::vec3 up = glm::normalize(glm::cross(right, fwd));
            const auto draw_cone = [&](const float deg, const ImU32 col) {
                const float half_rad = glm::radians(deg * 0.5F);
                const float cos_h = std::cos(half_rad);
                const float sin_h = std::sin(half_rad);
                const float cone_len = std::min(src.max_distance, 12.0F);
                for (int i = 0; i < 4; ++i) {
                    const float ang = two_pi * 0.25F * static_cast<float>(i);
                    const glm::vec3 radial =
                        right * std::cos(ang) + up * std::sin(ang);
                    const glm::vec3 ray_dir = fwd * cos_h + radial * sin_h;
                    draw_segment(center, center + ray_dir * cone_len, col);
                }
            };
            draw_cone(src.inner_cone_degrees, IM_COL32(120, 240, 255, 210));
            draw_cone(src.outer_cone_degrees, IM_COL32(72, 164, 240, 150));
        }
    }

    if (const auto zone_opt = scene.reverb_zone(node_id);
        zone_opt && zone_opt->get().enabled) {
        const AudioReverbZoneComponent& zone = zone_opt->get();
        draw_sphere(zone.inner_radius, IM_COL32(198, 118, 255, 220));
        draw_sphere(zone.outer_radius, IM_COL32(150, 84, 224, 150));
    }
}

void draw_skeleton_wireframe(
    ImDrawList* const draw_list,
    const SceneDocument& scene,
    const Renderer& renderer,
    const AnimatorRuntimeSystem* const runtime,
    const SceneNodeId selected_node,
    const glm::mat4& view_projection,
    const ImVec2 image_minimum,
    const float image_width,
    const float image_height,
    std::vector<SkeletonDebugSegment>& segments_scratch) noexcept {
    if (draw_list == nullptr || !scene.valid(selected_node) ||
        image_width <= 1.0F || image_height <= 1.0F ||
        runtime == nullptr) {
        return;
    }
    const auto node_opt = scene.node(selected_node);
    if (!node_opt || node_opt->get().kind != SceneNodeKind::model ||
        node_opt->get().asset_path.empty()) {
        return;
    }
    const CookedSkeletonAsset* const skeleton =
        renderer.find_model_skeleton(node_opt->get().asset_path);
    const auto world_opt = scene_world_matrix(scene, selected_node);
    if (skeleton == nullptr || skeleton->bones.empty() || !world_opt) {
        return;
    }
    const auto anim_comp = scene.animator(selected_node);
    segments_scratch.clear();
    runtime->collect_debug_skeleton_segments(
        selected_node,
        *world_opt,
        *skeleton,
        segments_scratch,
        anim_comp ? &anim_comp->get() : nullptr);

    const auto project_point = [&](const glm::vec3 world_pt,
                                   ImVec2& out_screen) noexcept {
        const glm::vec4 clip = view_projection * glm::vec4(world_pt, 1.0F);
        if (!std::isfinite(clip.w) || clip.w <= 0.01F) {
            return false;
        }
        const glm::vec3 ndc = glm::vec3(clip) / clip.w;
        out_screen = ImVec2(
            image_minimum.x + (ndc.x * 0.5F + 0.5F) * image_width,
            image_minimum.y + (0.5F - ndc.y * 0.5F) * image_height);
        return std::isfinite(out_screen.x) && std::isfinite(out_screen.y);
    };

    constexpr ImU32 bone_color = IM_COL32(86, 224, 180, 230);
    constexpr ImU32 joint_color = IM_COL32(220, 255, 240, 240);
    constexpr ImU32 ik_color = IM_COL32(255, 204, 64, 240);
    for (const SkeletonDebugSegment& seg : segments_scratch) {
        ImVec2 sa{};
        ImVec2 sb{};
        if (!project_point(seg.world_a, sa) ||
            !project_point(seg.world_b, sb)) {
            continue;
        }
        if (seg.is_ik_marker) {
            draw_list->AddLine(sa, sb, ik_color, 1.75F);
            draw_list->AddCircle(sb, 4.0F, ik_color, 12, 1.5F);
        } else {
            draw_list->AddLine(sa, sb, bone_color, 2.0F);
            draw_list->AddCircleFilled(sb, 2.5F, joint_color, 8);
        }
    }
}

void draw_spline_and_camera_wireframe(
    ImDrawList* const draw_list,
    const SceneDocument& scene,
    const SceneNodeId selected_node,
    const glm::mat4& view_projection,
    const ImVec2 image_minimum,
    const float image_width,
    const float image_height,
    SequencerEditorUiState& sequencer_state) {
    if (draw_list == nullptr ||
        image_width <= 1.0F ||
        image_height <= 1.0F) {
        return;
    }

    const auto project_point = [&](const glm::vec3 world_pt,
                                   ImVec2& out_screen) noexcept -> bool {
        const glm::vec4 clip = view_projection * glm::vec4(world_pt, 1.0F);
        if (!std::isfinite(clip.w) || clip.w <= 0.01F) {
            return false;
        }
        const glm::vec3 ndc = glm::vec3(clip) / clip.w;
        out_screen = ImVec2(
            image_minimum.x + (ndc.x * 0.5F + 0.5F) * image_width,
            image_minimum.y + (0.5F - ndc.y * 0.5F) * image_height);
        return std::isfinite(out_screen.x) && std::isfinite(out_screen.y);
    };

    const auto draw_segment = [&](const glm::vec3 a,
                                  const glm::vec3 b,
                                  const ImU32 color,
                                  const float thickness = 1.75F) noexcept {
        ImVec2 sa{};
        ImVec2 sb{};
        if (project_point(a, sa) && project_point(b, sb)) {
            draw_list->AddLine(sa, sb, color, thickness);
        }
    };

    const auto owners = scene.splines().owners();
    const auto values = scene.splines().values();
    for (std::size_t i = 0U; i < owners.size(); ++i) {
        const SceneNodeId spline_node = owners[i];
        const SplineComponent& spline = values[i];
        if (!scene.valid(spline_node) || spline.point_count < 2U) {
            continue;
        }
        const auto world_opt = scene_world_matrix(scene, spline_node);
        if (!world_opt) {
            continue;
        }
        const glm::mat4& world = *world_opt;
        const bool is_selected = spline_node == selected_node;
        const ImU32 curve_color = is_selected
            ? IM_COL32(255, 198, 64, 240)
            : IM_COL32(76, 198, 245, 195);
        const ImU32 pt_color = is_selected
            ? IM_COL32(255, 240, 160, 255)
            : IM_COL32(160, 228, 255, 210);
        const std::size_t segments = std::clamp<std::size_t>(
            static_cast<std::size_t>(spline.point_count) * 16U,
            24U,
            256U);
        SplineSample prev = evaluate_spline(spline, world, 0.0F);
        for (std::size_t s = 1U; s <= segments; ++s) {
            const float u = static_cast<float>(s) / static_cast<float>(segments);
            const SplineSample curr = evaluate_spline(spline, world, u);
            draw_segment(
                prev.position,
                curr.position,
                curve_color,
                is_selected ? 2.4F : 1.6F);
            prev = curr;
        }
        for (std::uint32_t p = 0U; p < spline.point_count; ++p) {
            const glm::vec3 wp = glm::vec3(
                world * glm::vec4(spline.points[p].position, 1.0F));
            ImVec2 sp{};
            if (project_point(wp, sp)) {
                draw_list->AddCircleFilled(
                    sp, is_selected ? 4.2F : 3.0F, pt_color, 10);
            }
            if (spline.basis == SplineBasis::cubic_hermite && is_selected) {
                const glm::mat3 linear_mat(world);
                draw_segment(
                    wp,
                    wp + linear_mat * spline.points[p].tangent_out * 0.35F,
                    IM_COL32(255, 118, 96, 220),
                    1.2F);
                draw_segment(
                    wp,
                    wp - linear_mat * spline.points[p].tangent_in * 0.35F,
                    IM_COL32(128, 220, 140, 200),
                    1.2F);
            }
        }
    }

    if (sequencer_state.wireframe_scene_instance_id != scene.instance_id() ||
        sequencer_state.wireframe_content_revision != scene.content_revision() ||
        sequencer_state.wireframe_structure_revision != scene.structure_revision()) {
        sequencer_state.wireframe_cameras.clear();
        scene.build_world_nodes(
            sequencer_state.wireframe_world_nodes,
            sequencer_state.wireframe_ancestors);
        for (const SceneWorldNode& wn : sequencer_state.wireframe_world_nodes) {
            if (wn.kind == SceneNodeKind::camera && wn.world_visible) {
                sequencer_state.wireframe_cameras.push_back(
                    SequencerEditorUiState::CachedCameraWireframe{
                        .id = wn.id,
                        .world_matrix = wn.world_matrix,
                    });
            }
        }
        sequencer_state.wireframe_scene_instance_id = scene.instance_id();
        sequencer_state.wireframe_content_revision = scene.content_revision();
        sequencer_state.wireframe_structure_revision = scene.structure_revision();
    }
    for (const auto& cam : sequencer_state.wireframe_cameras) {
        const bool is_selected = cam.id == selected_node;
        const ImU32 cam_color = is_selected
            ? IM_COL32(255, 224, 96, 240)
            : IM_COL32(150, 210, 235, 175);
        const glm::vec3 origin = glm::vec3(cam.world_matrix[3]);
        // Looking through a camera leaves only its floating blue frame on screen.
        ImVec2 projected_origin{};
        if (!is_selected && !project_point(origin, projected_origin)) continue;
        const auto safe_norm = [](const glm::vec3 v, const glm::vec3 fb) noexcept {
            const float ls = glm::dot(v, v);
            return ls > 1.0e-6F ? v / std::sqrt(ls) : fb;
        };
        const glm::vec3 right = safe_norm(
            glm::vec3(cam.world_matrix[0]), glm::vec3(1.0F, 0.0F, 0.0F));
        const glm::vec3 up = safe_norm(
            glm::vec3(cam.world_matrix[1]), glm::vec3(0.0F, 1.0F, 0.0F));
        const glm::vec3 fwd = safe_norm(
            -glm::vec3(cam.world_matrix[2]), glm::vec3(0.0F, 0.0F, -1.0F));

        constexpr float depth = 0.9F;
        constexpr float hw = 0.45F;
        constexpr float hh = 0.28F;
        const glm::vec3 c = origin + fwd * depth;
        const glm::vec3 tl = c - right * hw + up * hh;
        const glm::vec3 tr = c + right * hw + up * hh;
        const glm::vec3 br = c + right * hw - up * hh;
        const glm::vec3 bl = c - right * hw - up * hh;
        draw_segment(origin, tl, cam_color, is_selected ? 2.0F : 1.3F);
        draw_segment(origin, tr, cam_color, is_selected ? 2.0F : 1.3F);
        draw_segment(origin, br, cam_color, is_selected ? 2.0F : 1.3F);
        draw_segment(origin, bl, cam_color, is_selected ? 2.0F : 1.3F);
        draw_segment(tl, tr, cam_color, is_selected ? 2.0F : 1.3F);
        draw_segment(tr, br, cam_color, is_selected ? 2.0F : 1.3F);
        draw_segment(br, bl, cam_color, is_selected ? 2.0F : 1.3F);
        draw_segment(bl, tl, cam_color, is_selected ? 2.0F : 1.3F);
        // Up triangle indicator above frustum top edge.
        const glm::vec3 top_apex = c + up * (hh + 0.16F);
        draw_segment(tl * 0.7F + tr * 0.3F, top_apex, cam_color, 1.3F);
        draw_segment(tr * 0.7F + tl * 0.3F, top_apex, cam_color, 1.3F);
    }
}

void draw_navigation_and_ai_debug(
    ImDrawList* const draw_list,
    const SceneDocument& scene,
    const SceneNodeId selected_node,
    const glm::mat4& view_proj,
    const ImVec2 image_minimum,
    const float image_width,
    const float image_height,
    const NavMeshData* const navmesh,
    const NavigationRuntime* const nav_runtime,
    const NpcAiRuntimeSystem* const npc_ai,
    const NavPath* const preview_path,
    const bool has_preview_path,
    const glm::vec3 preview_start,
    const glm::vec3 preview_goal) noexcept {
    if (draw_list == nullptr || image_width <= 1.0F || image_height <= 1.0F) {
        return;
    }

    const auto project_point = [&](const glm::vec3 world_pos,
                                   ImVec2& out_screen) noexcept -> bool {
        const glm::vec4 clip = view_proj * glm::vec4(world_pos, 1.0F);
        if (clip.w <= 1.0e-4F) {
            return false;
        }
        const glm::vec3 ndc = glm::vec3(clip) / clip.w;
        out_screen = ImVec2(
            image_minimum.x + (ndc.x * 0.5F + 0.5F) * image_width,
            image_minimum.y + (0.5F - ndc.y * 0.5F) * image_height);
        return std::isfinite(out_screen.x) && std::isfinite(out_screen.y);
    };

    const auto draw_segment = [&](const glm::vec3 a,
                                  const glm::vec3 b,
                                  const ImU32 color,
                                  const float thickness = 1.4F) noexcept {
        ImVec2 sa{};
        ImVec2 sb{};
        if (project_point(a, sa) && project_point(b, sb)) {
            draw_list->AddLine(sa, sb, color, thickness);
        }
    };

    const auto draw_wire_box = [&](const glm::vec3 center,
                                   const glm::mat3& axes,
                                   const glm::vec3 half,
                                   const ImU32 color,
                                   const float thickness) noexcept {
        std::array<glm::vec3, 8U> c{};
        std::size_t k = 0U;
        for (int sx : {-1, 1}) {
            for (int sy : {-1, 1}) {
                for (int sz : {-1, 1}) {
                    c[k++] = center +
                        axes[0] * (static_cast<float>(sx) * half.x) +
                        axes[1] * (static_cast<float>(sy) * half.y) +
                        axes[2] * (static_cast<float>(sz) * half.z);
                }
            }
        }
        constexpr std::array<std::pair<std::size_t, std::size_t>, 12U> edges{{
            {0U, 1U}, {2U, 3U}, {4U, 5U}, {6U, 7U},
            {0U, 2U}, {1U, 3U}, {4U, 6U}, {5U, 7U},
            {0U, 4U}, {1U, 5U}, {2U, 6U}, {3U, 7U},
        }};
        for (const auto& [i0, i1] : edges) {
            draw_segment(c[i0], c[i1], color, thickness);
        }
    };

    const auto draw_ground_circle = [&](const glm::vec3 center,
                                        const float radius,
                                        const ImU32 color,
                                        const int segs,
                                        const float thickness) noexcept {
        if (radius <= 0.02F) {
            return;
        }
        const float step = 6.2831853F / static_cast<float>(segs);
        for (int s = 0; s < segs; ++s) {
            const float a0 = static_cast<float>(s) * step;
            const float a1 = static_cast<float>(s + 1) * step;
            const glm::vec3 p0 = center +
                glm::vec3(std::cos(a0) * radius, 0.0F, std::sin(a0) * radius);
            const glm::vec3 p1 = center +
                glm::vec3(std::cos(a1) * radius, 0.0F, std::sin(a1) * radius);
            draw_segment(p0, p1, color, thickness);
        }
    };

    const auto draw_parabolic_arc = [&](const glm::vec3 start,
                                        const glm::vec3 end,
                                        const float apex_boost,
                                        const ImU32 color,
                                        const float thickness) noexcept {
        constexpr int arc_segs = 10;
        glm::vec3 prev = start;
        for (int s = 1; s <= arc_segs; ++s) {
            const float t = static_cast<float>(s) / static_cast<float>(arc_segs);
            glm::vec3 pt = glm::mix(start, end, t);
            pt.y += 4.0F * apex_boost * t * (1.0F - t);
            draw_segment(prev, pt, color, thickness);
            prev = pt;
        }
        ImVec2 ss{};
        ImVec2 se{};
        if (project_point(start, ss)) {
            draw_list->AddCircleFilled(ss, 4.0F, color, 10);
        }
        if (project_point(end, se)) {
            draw_list->AddCircleFilled(se, 4.0F, color, 10);
        }
    };

    // 1. Baked NavMesh polygons, portals, and off-mesh links.
    if (navmesh != nullptr && !navmesh->polygons.empty()) {
        const ImU32 poly_edge = IM_COL32(64, 212, 198, 175);
        const ImU32 portal_col = IM_COL32(120, 238, 255, 95);
        const std::size_t poly_step =
            navmesh->polygons.size() > 1500U ? 2U : 1U;
        for (std::size_t i = 0U; i < navmesh->polygons.size(); i += poly_step) {
            const NavMeshPolygon& p = navmesh->polygons[i];
            const glm::vec3 v0(p.min_xz.x, p.corner_y[0U] + 0.04F, p.min_xz.y);
            const glm::vec3 v1(p.max_xz.x, p.corner_y[1U] + 0.04F, p.min_xz.y);
            const glm::vec3 v2(p.max_xz.x, p.corner_y[2U] + 0.04F, p.max_xz.y);
            const glm::vec3 v3(p.min_xz.x, p.corner_y[3U] + 0.04F, p.max_xz.y);
            draw_segment(v0, v1, poly_edge, 1.15F);
            draw_segment(v1, v2, poly_edge, 1.15F);
            draw_segment(v2, v3, poly_edge, 1.15F);
            draw_segment(v3, v0, poly_edge, 1.15F);
        }
        const std::size_t portal_step =
            navmesh->portals.size() > 2500U ? 2U : 1U;
        for (std::size_t i = 0U; i < navmesh->portals.size(); i += portal_step) {
            const NavMeshPortalLink& link = navmesh->portals[i];
            draw_segment(
                link.portal_left + glm::vec3(0.0F, 0.05F, 0.0F),
                link.portal_right + glm::vec3(0.0F, 0.05F, 0.0F),
                portal_col,
                1.0F);
        }
        for (const NavMeshOffMeshConnection& om : navmesh->off_mesh_links) {
            const float boost =
                om.traversal_kind == OffMeshTraversalKind::jump
                    ? std::max(om.jump_height, 0.45F)
                    : 0.25F;
            draw_parabolic_arc(
                om.start_pos + glm::vec3(0.0F, 0.08F, 0.0F),
                om.end_pos + glm::vec3(0.0F, 0.08F, 0.0F),
                boost,
                IM_COL32(255, 192, 72, 230),
                2.0F);
        }
    }

    // 2. Dynamic obstacles (live blockers in Play, or scene NavObstacles in Edit).
    if (nav_runtime != nullptr) {
        for (const DynamicNavBlocker& b : nav_runtime->dynamic_blockers()) {
            const ImU32 obs_col = b.block_navigation
                ? IM_COL32(248, 92, 92, 225)
                : IM_COL32(255, 168, 72, 210);
            if (b.shape == NavObstacleShape::cylinder) {
                const float r = b.radius + b.margin;
                const float hh = b.height * 0.5F;
                draw_ground_circle(
                    b.center + glm::vec3(0.0F, hh, 0.0F), r, obs_col, 16, 1.5F);
                draw_ground_circle(
                    b.center - glm::vec3(0.0F, hh, 0.0F), r, obs_col, 16, 1.5F);
            } else {
                draw_wire_box(
                    b.center,
                    b.axes,
                    b.half_extents + glm::vec3(b.margin, 0.0F, b.margin),
                    obs_col,
                    1.5F);
            }
        }
    } else {
        for (const SceneNodeId obs_id : scene.nav_obstacles().owners()) {
            const auto obs_opt = scene.nav_obstacle(obs_id);
            const auto w_opt = scene_world_matrix(scene, obs_id);
            if (!obs_opt || !w_opt || !obs_opt->get().enabled) {
                continue;
            }
            const NavObstacleComponent& obs = obs_opt->get();
            const ImU32 obs_col = (obs_id == selected_node)
                ? IM_COL32(255, 228, 96, 250)
                : (obs.block_navigation ? IM_COL32(248, 92, 92, 210)
                                        : IM_COL32(255, 168, 72, 195));
            const glm::mat4& w = *w_opt;
            const glm::vec3 sx = glm::vec3(w[0]);
            const glm::vec3 sy = glm::vec3(w[1]);
            const glm::vec3 sz = glm::vec3(w[2]);
            const float lx = std::max(glm::length(sx), 1.0e-3F);
            const float ly = std::max(glm::length(sy), 1.0e-3F);
            const float lz = std::max(glm::length(sz), 1.0e-3F);
            const glm::mat3 axes(sx / lx, sy / ly, sz / lz);
            const glm::vec3 center = glm::vec3(w * glm::vec4(obs.center_offset, 1.0F));
            if (obs.shape == NavObstacleShape::cylinder) {
                const float r = obs.radius * std::max(lx, lz) + obs.margin;
                const float hh = obs.height * ly * 0.5F;
                draw_ground_circle(
                    center + glm::vec3(0.0F, hh, 0.0F), r, obs_col, 16, 1.5F);
                draw_ground_circle(
                    center - glm::vec3(0.0F, hh, 0.0F), r, obs_col, 16, 1.5F);
            } else {
                const glm::vec3 half = obs.half_extents * glm::vec3(lx, ly, lz) +
                    glm::vec3(obs.margin, 0.0F, obs.margin);
                draw_wire_box(center, axes, half, obs_col, 1.5F);
            }
        }
        for (const SceneNodeId lid : scene.off_mesh_links().owners()) {
            const auto l_opt = scene.off_mesh_link(lid);
            const auto w_opt = scene_world_matrix(scene, lid);
            if (!l_opt || !w_opt || !l_opt->get().enabled) {
                continue;
            }
            const OffMeshLinkComponent& link = l_opt->get();
            const glm::vec3 start_w =
                glm::vec3(*w_opt * glm::vec4(link.start_offset, 1.0F));
            glm::vec3 end_w =
                glm::vec3(*w_opt * glm::vec4(link.end_offset, 1.0F));
            if (link.target_node_uuid) {
                const SceneNodeId tid = scene.find_by_uuid(link.target_node_uuid);
                if (const auto tw = scene_world_matrix(scene, tid)) {
                    end_w = glm::vec3(*tw * glm::vec4(link.end_offset, 1.0F));
                }
            }
            draw_parabolic_arc(
                start_w + glm::vec3(0.0F, 0.08F, 0.0F),
                end_w + glm::vec3(0.0F, 0.08F, 0.0F),
                link.traversal_kind == OffMeshTraversalKind::jump
                    ? std::max(link.jump_height, 0.45F)
                    : 0.25F,
                lid == selected_node
                    ? IM_COL32(255, 240, 120, 255)
                    : IM_COL32(255, 192, 72, 220),
                2.0F);
        }
    }

    // 3. Test path polyline in Edit mode.
    if (has_preview_path && preview_path != nullptr &&
        preview_path->waypoint_count > 0U) {
        const ImU32 path_col = IM_COL32(108, 255, 128, 245);
        for (std::uint32_t i = 0U; i < preview_path->waypoint_count; ++i) {
            const NavPathWaypoint& wp = preview_path->waypoints[i];
            const glm::vec3 p_up = wp.position + glm::vec3(0.0F, 0.14F, 0.0F);
            ImVec2 sp{};
            if (project_point(p_up, sp)) {
                draw_list->AddCircleFilled(sp, 4.0F, path_col, 10);
            }
            if (i > 0U) {
                const glm::vec3 prev_up =
                    preview_path->waypoints[i - 1U].position +
                    glm::vec3(0.0F, 0.14F, 0.0F);
                draw_segment(prev_up, p_up, path_col, 2.5F);
            }
            if (wp.is_off_mesh_traversal) {
                draw_parabolic_arc(
                    wp.position + glm::vec3(0.0F, 0.14F, 0.0F),
                    wp.off_mesh_end + glm::vec3(0.0F, 0.14F, 0.0F),
                    std::max(wp.jump_height, 0.45F),
                    IM_COL32(255, 232, 92, 250),
                    2.6F);
            }
        }
        ImVec2 ss{};
        ImVec2 sg{};
        if (project_point(preview_start + glm::vec3(0.0F, 0.15F, 0.0F), ss)) {
            draw_list->AddCircle(ss, 7.0F, IM_COL32(100, 220, 255, 255), 14, 2.0F);
        }
        if (project_point(preview_goal + glm::vec3(0.0F, 0.15F, 0.0F), sg)) {
            draw_list->AddCircle(sg, 7.0F, IM_COL32(255, 110, 110, 255), 14, 2.0F);
        }
    }

    // 4. Live NPC paths, FOV vision cones, and heard noise indicators.
    if (npc_ai != nullptr) {
        for (const SceneNodeId npc_id : scene.npc_ais().owners()) {
            const auto npc_opt = scene.npc_ai(npc_id);
            const NpcRuntimeAgent* const agent = npc_ai->find_agent(npc_id);
            if (!npc_opt || agent == nullptr || !npc_opt->get().enabled) {
                continue;
            }
            const NpcAiComponent& npc = npc_opt->get();
            const glm::vec3 eye =
                agent->position + glm::vec3(0.0F, npc.eye_height, 0.0F);
            const float yaw_rad = glm::radians(agent->facing_yaw_degrees);
            const float half_fov = glm::radians(npc.sight_fov_degrees * 0.5F);
            const float range = std::min(npc.sight_range, 28.0F);
            const ImU32 cone_col = agent->perception.can_see_target
                ? IM_COL32(255, 76, 76, 230)
                : IM_COL32(255, 220, 96, 175);
            const glm::vec3 left_dir(
                std::sin(yaw_rad - half_fov), 0.0F, std::cos(yaw_rad - half_fov));
            const glm::vec3 right_dir(
                std::sin(yaw_rad + half_fov), 0.0F, std::cos(yaw_rad + half_fov));
            draw_segment(eye, eye + left_dir * range, cone_col, 1.5F);
            draw_segment(eye, eye + right_dir * range, cone_col, 1.5F);
            constexpr int arc_steps = 8;
            for (int k = 0; k < arc_steps; ++k) {
                const float a0 = yaw_rad - half_fov +
                    (2.0F * half_fov) * (static_cast<float>(k) / static_cast<float>(arc_steps));
                const float a1 = yaw_rad - half_fov +
                    (2.0F * half_fov) * (static_cast<float>(k + 1) / static_cast<float>(arc_steps));
                draw_segment(
                    eye + glm::vec3(std::sin(a0), 0.0F, std::cos(a0)) * range,
                    eye + glm::vec3(std::sin(a1), 0.0F, std::cos(a1)) * range,
                    cone_col,
                    1.2F);
            }

            if (agent->has_active_path &&
                agent->current_path.waypoint_count > 0U) {
                glm::vec3 prev = agent->position + glm::vec3(0.0F, 0.14F, 0.0F);
                for (std::uint32_t w = agent->current_waypoint_index;
                     w < agent->current_path.waypoint_count;
                     ++w) {
                    const glm::vec3 cur =
                        agent->current_path.waypoints[w].position +
                        glm::vec3(0.0F, 0.14F, 0.0F);
                    draw_segment(prev, cur, IM_COL32(96, 240, 255, 225), 2.1F);
                    prev = cur;
                }
            }
            if (agent->investigating_noise) {
                draw_ground_circle(
                    agent->latched_noise_pos + glm::vec3(0.0F, 0.12F, 0.0F),
                    0.85F,
                    IM_COL32(255, 140, 64, 235),
                    16,
                    2.0F);
            }
        }
    }
}

} // namespace

#ifdef NANE_EDITOR_WHITEBOX
SceneNodeId EditorUi::place_white_box(SceneDocument& scene, const WhiteBoxTool& brush, glm::vec3 base) {
    if (play_state_ != EditorPlayState::edit || sequencer_preview_active()) return {};
    SceneDocument before(scene);
    const auto root = brush.create(scene, base);
    if (root) {
        push_undo_snapshot(std::move(before));
        static_cast<void>(select_node(scene, root));
    }
    return root;
}
#endif

namespace {

struct SceneToolsLayout {
    ImVec2 size;
    float combo_width;
    bool inline_speed;
};

SceneToolsLayout scene_tools_layout(float image_width, bool compact) {
    const float side = std::max(ImGui::GetFrameHeight(), compact ? 26.0F : 30.0F);
    const float combo = ImGui::CalcTextSize("Perspective").x + ImGui::GetFrameHeight()
        + 2.F * ImGui::GetStyle().FramePadding.x + 5.F;
    const float buttons = side + combo + 18.F;
    const float slider = ImGui::GetFontSize() * 10.0F;
    const bool fits = image_width >= buttons + slider + 160.0F;
    return {{buttons + (fits ? slider : 0.0F), side + 10}, combo, fits};
}

void camera_speed_slider(EditorWorkspace& workspace) {
    ImGui::SetNextItemWidth(-1.0F);
    ImGui::SliderFloat("##CameraSpeed", &workspace.camera_speed_multiplier,
        EditorWorkspace::min_camera_speed_multiplier, EditorWorkspace::max_camera_speed_multiplier,
        "Camera speed  %.2fx", ImGuiSliderFlags_Logarithmic | ImGuiSliderFlags_AlwaysClamp);
    if (ImGui::IsItemHovered()) {
        const FlyCameraConfig config{};
        const float speed = config.movement_speed * workspace.camera_speed_multiplier;
        ImGui::SetTooltip("Fly at %.2f m/s  |  Shift: %.2f m/s\nCtrl-click to type a multiplier.",
                          speed, speed * config.boost_multiplier);
    }
}

} // namespace

void EditorUi::draw_scene_image(
    const SceneDocument& scene, Renderer& renderer, const PerformanceSnapshot& performance,
    const std::chrono::steady_clock::time_point now, const bool fullscreen) {
    const ImVec2 available = ImGui::GetContentRegionAvail();
    const auto* viewport = ImGui::GetWindowViewport();
    const ImVec2 scale = fullscreen ? viewport->FramebufferScale : ImVec2(viewport->DpiScale, viewport->DpiScale);
    const std::uint32_t width = static_cast<std::uint32_t>(
        std::max(available.x * scale.x, 64.0F));
    const std::uint32_t height = static_cast<std::uint32_t>(
        std::max(available.y * scale.y, 64.0F));
    const bool primary_view = fullscreen || !external_game_window_open_;
    if (primary_view || play_state_ == EditorPlayState::edit) {
        request_viewport_extent(
            RenderExtent{width, height}, now);
    }
    ImGui::Image(
        scene_texture_,
        available,
        ImVec2(0.0F, 0.0F),
        ImVec2(1.0F, 1.0F));
    if (ImGui::IsItemVisible()) {
        scene_window_ = ImGui::GetWindowViewport()->ID;
        if (scene_window_ == ImGui::GetMainViewport()->ID) {
            main_scene_min_ = ImGui::GetItemRectMin();
            main_scene_max_ = ImGui::GetItemRectMax();
        }
    }
    const bool viewport_clicked =
        ImGui::IsItemClicked(ImGuiMouseButton_Left);
    const bool viewport_hovered_now = ImGui::IsItemHovered();
    if (primary_view) {
        update_play_viewport_mouse(
            ImGui::GetItemRectMin(),
            ImGui::GetItemRectMax(),
            viewport_clicked,
            viewport_hovered_now);
    }
    if (primary_view || viewport_clicked) {
        update_game_mouse_capture(viewport_clicked);
    }
    const bool viewport_activated =
        viewport_clicked ||
        ImGui::IsItemClicked(ImGuiMouseButton_Right);
    viewport_hovered_ = viewport_hovered_now;
    viewport_focused_ = ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows);
    if (viewport_activated) {
        // Dear ImGui focuses windows implicitly only for LMB clicks.
        ImGui::SetWindowFocus();
        viewport_focused_ = true;
    }
    if (workspace_.viewport_stats && ImGui::IsItemVisible()) {
        const auto format_ms = [](double ms, char (&label)[32]) {
            if (ms >= 0.0) std::snprintf(label, sizeof(label), "%.3f ms", ms);
            else std::snprintf(label, sizeof(label), "n/a");
        };
        char cpu[32]{}, gpu[32]{}, stats[192]{};
        format_ms(performance.latest.cpu_frame_ms, cpu);
        format_ms(performance.latest.gpu_frame_ms, gpu);
        const RenderExtent extent = renderer.editor_viewport_extent();
        std::snprintf(stats, sizeof(stats),
            "%.0f FPS\nCPU %s  |  GPU %s\n%llu tris  |  %u nodes\n%u x %u",
            performance.one_second_average_fps, cpu, gpu,
            static_cast<unsigned long long>(renderer.triangle_count()), scene.size(), extent.width, extent.height);
        const ImVec2 minimum = ImGui::GetItemRectMin();
        const ImVec2 maximum = ImGui::GetItemRectMax();
        const float x = std::max(minimum.x + 10.0F, maximum.x - ImGui::CalcTextSize(stats).x - 39.0F);
        const float y = std::max(minimum.y + 10.F, maximum.y - ImGui::CalcTextSize(stats).y - 28.F);
        ImDrawList* draw = ImGui::GetWindowDrawList();
        draw->PushClipRect(minimum, maximum, true);
        ui_kit_.viewport_badge(ImVec2(x, y), stats, EditorTone::neutral);
        draw->PopClipRect();
    }
}

void EditorUi::draw_viewport_content(
    SceneDocument& scene,
    Renderer& renderer,
    FlyCamera& camera,
    const PerformanceSnapshot& performance,
    const std::chrono::steady_clock::time_point now,
    const bool fullscreen) {
    const bool editable = play_state_ == EditorPlayState::edit;
    viewport_focused_ = ImGui::IsWindowFocused(
        ImGuiFocusedFlags_RootAndChildWindows);
    const ImGuiIO& io = ImGui::GetIO();
    const bool viewport_shortcuts =
        editable && viewport_focused_ && !io.WantTextInput &&
        !ImGui::IsMouseDown(ImGuiMouseButton_Right);
#ifdef NANE_EDITOR_WHITEBOX
    const bool placing_piece = editable && white_box_.placing();
#else
    constexpr bool placing_piece = false;
#endif
    if (focus_selection_requested_) {
        static_cast<void>(focus_selection(scene, renderer, camera));
        focus_selection_requested_ = false;
    }
    handle_scene_delete_shortcut(scene);
    if (viewport_shortcuts && !placing_piece) {
        if (!io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_W, false)) {
            workspace_.operation = EditorGizmoOperation::translate;
        }
        if (!io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_E, false)) {
            workspace_.operation = EditorGizmoOperation::rotate;
        }
        if (!io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_R, false)) {
            workspace_.operation = EditorGizmoOperation::scale;
        }
        if (!io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_F, false)) {
            static_cast<void>(focus_selection(scene, renderer, camera));
        }
        if (io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_D, false)) {
            std::uint32_t duplicated_nodes = 0U;
            std::string duplicate_error;
            if (!duplicate_selection(
                    scene, duplicated_nodes, duplicate_error)) {
                asset_error_ = std::move(duplicate_error);
            }
        }
    }

    // The same image item defines picking coordinates and the gizmo rectangle
    // in both the docked window and the borderless fullscreen window.
    draw_scene_image(scene, renderer, performance, now, fullscreen);
    const bool viewport_clicked = ImGui::IsItemClicked(ImGuiMouseButton_Left);
    const bool viewport_hovered_now = viewport_hovered_;
    const ImVec2 image_minimum = ImGui::GetItemRectMin();
    const ImVec2 image_maximum = ImGui::GetItemRectMax();
    if (!fullscreen) {
        ImGui::GetWindowDrawList()->AddRect(image_minimum, image_maximum,
            ImGui::ColorConvertFloat4ToU32(EditorUiKit::border_color()), 3.0F);
    }
    if (!editable || placing_piece) {
        ui_kit_.viewport_badge(ImVec2(image_minimum.x + 10.0F, image_maximum.y - 35.0F),
            editable ? (placing_piece ? "LMB Place  /  Esc Finish" : "Scene View") :
            play_state_ == EditorPlayState::paused ? "Paused" :
            game_mouse_window_id_ != 0U ? "Playing  /  Esc Release" : "Playing  /  Click to capture",
            editable ? EditorTone::neutral : EditorTone::success);
    }

    const float image_width = image_maximum.x - image_minimum.x;
    const float image_height = image_maximum.y - image_minimum.y;
    const float viewport_fov = renderer.vertical_fov_degrees();
    const glm::mat4 view = camera.view_matrix();
    const glm::mat4 projection = editor_projection(
        image_width, image_height, viewport_fov);

    draw_collider_wireframe(
        ImGui::GetWindowDrawList(),
        scene,
        renderer,
        selected_node_,
        projection * view,
        image_minimum,
        image_width,
        image_height);
    draw_audio_wireframe(
        ImGui::GetWindowDrawList(),
        scene,
        selected_node_,
        projection * view,
        image_minimum,
        image_width,
        image_height);
    if (workspace_.skeleton) {
        const AnimatorRuntimeSystem* const runtime =
            play_state_ != EditorPlayState::edit
                ? (gameplay_session_ != nullptr
                       ? &gameplay_session_->animator_runtime()
                       : nullptr)
                : edit_animator_preview_;
        draw_skeleton_wireframe(
            ImGui::GetWindowDrawList(),
            scene,
            renderer,
            runtime,
            selected_node_,
            projection * view,
            image_minimum,
            image_width,
            image_height,
            skeleton_wireframe_scratch_);
    }
    if (sequencer_ui_ != nullptr &&
        image_width > 1.0F &&
        image_height > 1.0F) {
        sequencer_ui_->eval_scratch.viewport_aspect =
            image_width / image_height;
        if (sequencer_ui_->preview_active) {
            sequencer_ui_->last_eval_frame.letterbox_bar_fraction =
                compute_letterbox_bar_fraction(
                    sequencer_ui_->eval_scratch.viewport_aspect,
                    sequencer_ui_->sequence.letterbox_aspect);
        }
    }
    if (workspace_.splines && sequencer_ui_ != nullptr) {
        draw_spline_and_camera_wireframe(
            ImGui::GetWindowDrawList(),
            scene,
            selected_node_,
            projection * view,
            image_minimum,
            image_width,
            image_height,
            *sequencer_ui_);
    }

    if (workspace_.navigation) {
        const bool is_edit_nav = play_state_ == EditorPlayState::edit;
        const NavMeshData* nav_ptr = nullptr;
        const NavigationRuntime* nav_rt = nullptr;
        const NpcAiRuntimeSystem* ai_rt = nullptr;
        if (is_edit_nav) {
            if (navigation_ui_ != nullptr) {
                nav_ptr = &navigation_ui_->preview_runtime.navmesh();
                if (!navigation_ui_->preview_runtime.dynamic_blockers().empty()) {
                    nav_rt = &navigation_ui_->preview_runtime;
                }
            }
        } else if (gameplay_session_ != nullptr) {
            nav_ptr = &gameplay_session_->navigation().navmesh();
            nav_rt = &gameplay_session_->navigation();
            ai_rt = &gameplay_session_->npc_ai();
        }
        ImDrawList* const nav_dl = ImGui::GetWindowDrawList();
        nav_dl->PushClipRect(image_minimum, image_maximum, true);
        draw_navigation_and_ai_debug(
            nav_dl,
            scene,
            selected_node_,
            projection * view,
            image_minimum,
            image_width,
            image_height,
            nav_ptr,
            nav_rt,
            ai_rt,
            navigation_ui_ != nullptr ? &navigation_ui_->last_test_path : nullptr,
            is_edit_nav && navigation_ui_ != nullptr && navigation_ui_->has_test_path,
            navigation_ui_ != nullptr ? navigation_ui_->test_start : glm::vec3{},
            navigation_ui_ != nullptr ? navigation_ui_->test_goal : glm::vec3{});
        nav_dl->PopClipRect();
    }

    if (play_state_ == EditorPlayState::edit &&
        sequencer_preview_active() &&
        sequencer_ui_ != nullptr) {
        ImDrawList* const vp_draw = ImGui::GetWindowDrawList();
        const CutsceneFrameResult& frame = sequencer_ui_->last_eval_frame;
        vp_draw->PushClipRect(image_minimum, image_maximum, true);
        if (frame.letterbox_bar_fraction > 0.001F) {
            const float bar_h = image_height * frame.letterbox_bar_fraction;
            vp_draw->AddRectFilled(
                image_minimum,
                ImVec2(image_maximum.x, image_minimum.y + bar_h),
                IM_COL32(0, 0, 0, 255));
            vp_draw->AddRectFilled(
                ImVec2(image_minimum.x, image_maximum.y - bar_h),
                image_maximum,
                IM_COL32(0, 0, 0, 255));
        }
        if (!frame.active_subtitle_text.empty()) {
            const auto resolve_sub = [&](const std::string_view key_or_text) {
                return gameplay_session_ != nullptr
                    ? gameplay_session_->localization().resolve(key_or_text)
                    : key_or_text;
            };
            const std::string_view speaker =
                resolve_sub(frame.active_subtitle_speaker);
            const std::string_view text =
                resolve_sub(frame.active_subtitle_text);
            std::array<char, 512U> sub_line{};
            if (!speaker.empty()) {
                std::snprintf(
                    sub_line.data(),
                    sub_line.size(),
                    "%.*s: %.*s",
                    static_cast<int>(speaker.size()),
                    speaker.data(),
                    static_cast<int>(text.size()),
                    text.data());
            } else {
                std::snprintf(
                    sub_line.data(),
                    sub_line.size(),
                    "%.*s",
                    static_cast<int>(text.size()),
                    text.data());
            }
            const ImVec2 txt_size = ImGui::CalcTextSize(sub_line.data());
            const float bar_h = image_height * frame.letterbox_bar_fraction;
            const ImVec2 txt_pos(
                image_minimum.x + std::max(8.0F, (image_width - txt_size.x) * 0.5F),
                image_maximum.y - std::max(bar_h, 12.0F) - txt_size.y - 14.0F);
            vp_draw->AddRectFilled(
                ImVec2(txt_pos.x - 10.0F, txt_pos.y - 6.0F),
                ImVec2(txt_pos.x + txt_size.x + 10.0F, txt_pos.y + txt_size.y + 6.0F),
                IM_COL32(10, 12, 16, 200),
                6.0F);
            const std::uint32_t rgba = frame.active_subtitle_color;
            const ImU32 sub_col = IM_COL32(
                (rgba >> 24U) & 0xFFU,
                (rgba >> 16U) & 0xFFU,
                (rgba >> 8U) & 0xFFU,
                rgba & 0xFFU);
            vp_draw->AddText(txt_pos, sub_col, sub_line.data());
        }
        vp_draw->PopClipRect();
    }

    bool gizmo_over = false;
    bool gizmo_using = false;
    // A small object's gizmo can cover its whole silhouette. Shift-click
    // must still toggle membership without starting an accidental drag.
    const bool group_click = viewport_clicked && io.KeyShift;
    if (editable && !group_click && !placing_piece && !sequencer_preview_active() && scene.valid(selected_node_) &&
        !selection_reserved(scene, true)) {
        if (auto world = scene_world_matrix(scene, selected_node_)) {
            ImGuizmo::SetDrawlist(ImGui::GetWindowDrawList());
            ImGuizmo::SetRect(
                image_minimum.x,
                image_minimum.y,
                image_width,
                image_height);
            ImGuizmo::SetOrthographic(false);
            ImGuizmo::Enable(true);
            ImGuizmo::PushID(static_cast<int>(selected_node_.index));
            std::array<float, 3U> translation_snap{
                workspace_.translation_snap,
                workspace_.translation_snap,
                workspace_.translation_snap,
            };
            const bool snap_active = workspace_.snap || io.KeyCtrl;
            const float* snap = nullptr;
            if (snap_active) {
                snap = workspace_.operation == EditorGizmoOperation::translate
                    ? translation_snap.data()
                    : workspace_.operation == EditorGizmoOperation::rotate
                    ? &workspace_.rotation_snap
                    : &workspace_.scale_snap;
            }
            const bool manipulated = ImGuizmo::Manipulate(
                glm::value_ptr(view),
                glm::value_ptr(projection),
                imguizmo_operation(workspace_.operation),
                imguizmo_space(workspace_.space),
                glm::value_ptr(*world),
                nullptr,
                snap);
            gizmo_over = ImGuizmo::IsOver();
            gizmo_using = ImGuizmo::IsUsing();
            ImGuizmo::PopID();
            if (manipulated) {
                const auto local = scene_local_transform_from_world(
                    scene, selected_node_, *world);
                if (local) {
                    const auto selected = scene.node(selected_node_);
                    if (selected && selected->get().transform != *local) {
                        if (!gizmo_edit_snapshot_) {
                            gizmo_edit_snapshot_ = scene;
                        }
                        if (group_anchor_ == selected_node_ && !additional_selection_.empty()) {
                            const auto previous = scene_world_matrix(scene, selected_node_);
                            const glm::mat4 delta = *world * glm::inverse(*previous);
                            const auto roots = selection_roots(scene);
                            std::vector<SceneTransform> transforms;
                            for (const auto root : roots) {
                                const auto old = scene_world_matrix(scene, root);
                                const auto next = old ? scene_local_transform_from_world(scene, root, delta * *old) : std::nullopt;
                                if (!next) break;
                                transforms.push_back(*next);
                            }
                            if (transforms.size() == roots.size()) {
                                for (std::size_t i = 0; i < roots.size(); ++i) scene.node(roots[i])->get().transform = transforms[i];
                                scene.mark_content_changed();
                            }
                        } else {
                            selected->get().transform = *local;
                            scene.mark_content_changed();
                        }
                    }
                } else {
                    asset_error_ =
                        "The gizmo result cannot be represented as a finite "
                        "positive-scale local transform.";
                }
            }
        }
    }
    if (gizmo_edit_snapshot_ && !gizmo_using) {
        push_undo_snapshot(std::move(*gizmo_edit_snapshot_));
        gizmo_edit_snapshot_.reset();
    }

#ifdef NANE_EDITOR_WHITEBOX
    if (placing_piece && viewport_hovered_now && !ImGui::IsMouseDown(ImGuiMouseButton_Right)) {
        const auto ray = viewport_ray(io.MousePos, image_minimum, image_maximum, camera, viewport_fov);
        if (ray) {
            const auto base = white_box_.placement(ray->origin, ray->direction, camera_far);
            if (base) {
                white_box_.preview(*base, projection * view, image_minimum, image_maximum);
                if (viewport_clicked && !place_white_box(scene, white_box_, *base)) {
                    asset_error_ = "White Box could not allocate the requested scene nodes.";
                }
            }
        }
    }
#endif
    bool canvas_hit = false;
#ifdef NANE_TEAM_UI
    if (editable && team_ui.enabled() && team_ui.show_markers && !placing_piece && !sequencer_preview_active()) {
        team_ui.set_scene(scene_path_);
        canvas_hit = team_ui.draw_pins(projection * view, image_minimum, image_maximum,
                                       viewport_hovered_now && !gizmo_using && !ImGui::GetDragDropPayload());
        if (canvas_hit) viewport_hovered_ = false;
    }
#endif
    if (viewport_clicked && !canvas_hit && editable && !placing_piece && !gizmo_over && !gizmo_using &&
        image_width > 1.F && image_height > 1.F) {
        const auto current = scene.node(selected_node_);
        const bool within = io.KeyAlt && current && (current->get().planting || current->get().vegetation);
        const glm::vec2 uv{(io.MousePos.x - image_minimum.x) / image_width,
                           (io.MousePos.y - image_minimum.y) / image_height};
        static_cast<void>(request_viewport_pick(scene, renderer, uv, !within && (io.KeyShift || io.KeyCtrl),
                                                within ? selected_node_ : SceneNodeId{}));
    }
    if (ImGui::BeginDragDropTarget()) {
#ifdef NANE_TEAM_UI
        if (team_ui.enabled() && editable && !sequencer_preview_active()) {
            const auto drop = team::accept_canvas_drop(team_ui.canvas_path, team_ui.seed);
            if (drop != team::Action::none) {
                if (const auto ray = viewport_ray(io.MousePos, image_minimum, image_maximum, camera, viewport_fov)) {
                    // Resolve the surface only on delivery. Empty scenes use the ground plane.
                    CollisionWorld world;
                    world.rebuild_from_scene(scene, {}, {&renderer, [](const void* context, SceneNodeId id) noexcept {
                        return static_cast<const Renderer*>(context)->editor_node_bounds(id);
                    }}, {&renderer, [](const void* context, std::string_view path) noexcept {
                        return static_cast<const Renderer*>(context)->editor_model_collision(path);
                    }});
                    const auto hit = world.raycast(ray->origin, ray->direction, camera_far);
                    const float t = std::abs(ray->direction.y) > .0001F ? -ray->origin.y / ray->direction.y : -1.F;
                    const auto point = hit ? hit->point :
                        ray->origin + (t > 0 && t < camera_far ? t : 10.F) * ray->direction;
                    team_ui.drop_point = {point.x, point.y, point.z};
                    team_ui.show(drop);
                }
            }
        }
#endif
        if (const ImGuiPayload* payload =
                ImGui::AcceptDragDropPayload(
                    "NANE_ASSET_PATH");
            payload != nullptr) {
            if (payload->Data == nullptr ||
                payload->DataSize <= 1 ||
                static_cast<std::size_t>(payload->DataSize) >
                    max_scene_asset_path_bytes + 1U) {
                asset_error_ =
                    "Dropped asset path is empty or exceeds "
                    "the scene path limit.";
            } else {
                const auto* bytes =
                    static_cast<const char*>(payload->Data);
                const std::size_t size =
                    static_cast<std::size_t>(
                        payload->DataSize);
                if (bytes[size - 1U] != '\0') {
                    asset_error_ =
                        "Dropped asset path is not terminated.";
                } else {
                    const std::string_view relative_path{
                        bytes, size - 1U};
                    static_cast<void>(
                        add_model_asset_to_scene(
                            scene, renderer, relative_path, {}));
                }
            }
        }
        ImGui::EndDragDropTarget();
    }
    // Project the world axes through the live camera. No cube or sphere obscures
    // the view, and the marker is entirely outside the picking path.
    if (editable && image_width > 300.F && image_height > 180.F) {
#ifdef NANE_UI_KIT_DESKTOP
        const auto r = camera.right(), u = camera.up();
        ui_kit_.orientation_marker({image_maximum.x - 57.F, image_minimum.y + 56.F},
            {{{r.x,-u.x}, {r.y,-u.y}, {r.z,-u.z}}});
#endif
    }
    // Draw after the image drop target. The child owns pointer hits over the tools.
    if (editable && image_width > 182.0F && image_height > 95.0F) {
        ImGui::SetCursorScreenPos(ImVec2(image_minimum.x + 10, image_minimum.y + 10));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(4, 4));
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(3, 3));
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::GetStyleColorVec4(ImGuiCol_WindowBg));
        const auto layout = scene_tools_layout(image_width, ui_kit_.compact());
        const bool tools = ImGui::BeginChild("##SceneTools", layout.size,
            ImGuiChildFlags_Borders, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
        ImGui::PopStyleColor();
        ImGui::PopStyleVar(2);
        if (tools) {
            ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(3, 3));
            ImGui::SetNextItemWidth(layout.combo_width);
            if (ImGui::BeginCombo("##Perspective", "Perspective")) {
                const auto align = [&](const char* label, float yaw, float pitch) {
                    if (!ImGui::Selectable(label)) return;
                    const auto bounds = renderer.editor_node_bounds(selected_node_,
                        placement_pick_.node == selected_node_ ? placement_pick_.placement : 0);
                    const auto center = bounds ? bounds->center : glm::vec3(0.F);
                    const float distance = bounds ? std::clamp(glm::length(bounds->extent)*2.8F, 2.F, 250.F)
                        : std::max(3.F, glm::length(camera.position()));
                    camera = FlyCamera(center, glm::radians(yaw), glm::radians(pitch));
                    camera.focus(center, distance);
                    renderer.request_exposure_reset();
                };
                align("Perspective", -116.F, -18.F);
                align("Front", -90.F, 0.F);
                align("Right", 180.F, 0.F);
                align("Top", -90.F, -89.F);
                ImGui::EndCombo();
            }
            ImGui::SameLine();
            if (ui_kit_.icon_button("SceneOptions", EditorIcon::options,
                    layout.inline_speed ? "Orientation, snap and overlays" : "Camera speed, orientation, snap and overlays"))
                ImGui::OpenPopup("SceneOptionsMenu");
            if (layout.inline_speed) {
                ImGui::SameLine(0.0F, 6.0F);
                ImGui::SetCursorPosY((layout.size.y - ImGui::GetFrameHeight()) * 0.5F);
                camera_speed_slider(workspace_);
            }
            ImGui::PopStyleVar();
            if (ImGui::BeginPopup("SceneOptionsMenu")) {
                if (ImGui::MenuItem("Move", "W", workspace_.operation == EditorGizmoOperation::translate))
                    workspace_.operation = EditorGizmoOperation::translate;
                if (ImGui::MenuItem("Rotate", "E", workspace_.operation == EditorGizmoOperation::rotate))
                    workspace_.operation = EditorGizmoOperation::rotate;
                if (ImGui::MenuItem("Scale", "R", workspace_.operation == EditorGizmoOperation::scale))
                    workspace_.operation = EditorGizmoOperation::scale;
                bool grid = grid_visible();
                if (ImGui::Checkbox("Studio grid", &grid))
                    workspace_.backdrop = grid ? EditorBackdrop::grid : EditorBackdrop::scene;
                ImGui::Separator();
                if (!layout.inline_speed) {
                    camera_speed_slider(workspace_);
                    ImGui::Separator();
                }
                ImGui::SetNextItemWidth(82.0F);
                const char* const spaces[] = {"World", "Local"};
                int space_index = workspace_.space == EditorGizmoSpace::world ? 0 : 1;
                if (ImGui::Combo(
                        "##GizmoSpace", &space_index, spaces,
                        static_cast<int>(std::size(spaces)))) {
                    workspace_.space = space_index == 0
                        ? EditorGizmoSpace::world
                        : EditorGizmoSpace::local;
                }
                if (ImGui::IsItemHovered()) {
                    ImGui::SetTooltip("Transform orientation");
                }
                ImGui::SameLine();
                static_cast<void>(ImGui::Checkbox("Snap", &workspace_.snap));
                ImGui::SameLine();
                ImGui::SetNextItemWidth(76.0F);
                float* snap_value = &workspace_.translation_snap;
                const char* snap_format = "%.2f";
                float snap_speed = 0.05F;
                if (workspace_.operation == EditorGizmoOperation::rotate) {
                    snap_value = &workspace_.rotation_snap;
                    snap_format = "%.0f deg";
                    snap_speed = 1.0F;
                } else if (workspace_.operation == EditorGizmoOperation::scale) {
                    snap_value = &workspace_.scale_snap;
                    snap_format = "%.2f";
                    snap_speed = 0.01F;
                }
                static_cast<void>(ImGui::DragFloat(
                    "##GizmoSnap", snap_value, snap_speed, 0.01F, 100.0F,
                    snap_format, ImGuiSliderFlags_AlwaysClamp));
                if (ImGui::IsItemHovered()) {
                    ImGui::SetTooltip(
                        "Snap step. Hold Ctrl for temporary snapping.");
                }
                ImGui::Separator();
                bool wireframe = renderer.wireframe();
                ImGui::BeginDisabled(!renderer.wireframe_supported());
                if (ImGui::Checkbox("Wireframe (F4)", &wireframe)) toggle_wireframe(renderer);
                ImGui::EndDisabled();
                static_cast<void>(ImGui::Checkbox("Skeleton", &workspace_.skeleton));
                static_cast<void>(ImGui::Checkbox("Splines", &workspace_.splines));
                static_cast<void>(ImGui::Checkbox("Nav & AI", &workspace_.navigation));

                ImGui::EndPopup();
            }
        }
        ImGui::EndChild();
    }
}

void EditorUi::build_external_game_window(
    const std::chrono::steady_clock::time_point now) {
    if (!external_game_window_open_ ||
        play_state_ == EditorPlayState::edit ||
        !platform_windows_enabled_) {
        external_game_window_open_ = false;
        return;
    }
    ImGuiWindowClass window_class{};
    window_class.ViewportFlagsOverrideSet =
        ImGuiViewportFlags_NoAutoMerge;
    ImGui::SetNextWindowClass(&window_class);
    const ImGuiViewport* main = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(
        ImVec2(
            main->Pos.x + 80.0F,
            main->Pos.y + 80.0F),
        ImGuiCond_Appearing);
    ImGui::SetNextWindowSize(
        ImVec2(1280.0F, 720.0F), ImGuiCond_FirstUseEver);
    if (editor_panels::begin(
            "Game##External",
            &external_game_window_open_,
            ImGuiWindowFlags_NoDocking |
                ImGuiWindowFlags_NoScrollbar |
                ImGuiWindowFlags_NoScrollWithMouse)) {
        const ImVec2 available = ImGui::GetContentRegionAvail();
        const float dpi = std::max(
            ImGui::GetWindowViewport()->DpiScale, 0.25F);
        const std::uint32_t width =
            static_cast<std::uint32_t>(
                std::max(available.x * dpi, 64.0F));
        const std::uint32_t height =
            static_cast<std::uint32_t>(
                std::max(available.y * dpi, 64.0F));
        request_viewport_extent(
            RenderExtent{width, height}, now);
        ImGui::Image(
            scene_texture_,
            available,
            ImVec2(0.0F, 0.0F),
            ImVec2(1.0F, 1.0F));
        if (ImGui::IsItemVisible()) game_window_ = ImGui::GetWindowViewport()->ID;
        const bool ext_clicked = ImGui::IsItemClicked(ImGuiMouseButton_Left);
        const bool ext_hovered = ImGui::IsItemHovered();
        update_play_viewport_mouse(
            ImGui::GetItemRectMin(),
            ImGui::GetItemRectMax(),
            ext_clicked,
            ext_hovered);
        update_game_mouse_capture(ext_clicked);
        const bool external_viewport_activated =
            ext_clicked ||
            ImGui::IsItemClicked(ImGuiMouseButton_Right);
        external_viewport_hovered_ = ext_hovered;
        if (external_viewport_activated) {
            ImGui::SetWindowFocus();
        }
        external_viewport_focused_ = ImGui::IsWindowFocused(
            ImGuiFocusedFlags_RootAndChildWindows);
    }
    ImGui::End();
}

void EditorUi::build_assets(
    SceneDocument& scene,
    Renderer& renderer) {
    if (external_drop_ != nullptr) {
        external_drop_->region_valid = false;
    }
    ImGui::SetNextWindowSize(
        ImVec2(720.0F, 270.0F), ImGuiCond_FirstUseEver);
    if (!editor_panels::begin("Assets", nullptr, panel_flags())) {
        ImGui::End();
        return;
    }
#ifdef NANE_TEAM_UI
    if (team_ui.enabled()) {
        if (ImGui::Button("Canvas assets")) show_team(team::Action::canvas_list);
        ImGui::SameLine();
    }
#endif
    if (ui_kit_.icon_button(
            "AssetsUp",
            EditorIcon::folder,
            "Go to parent folder")) {
        if (asset_browser_.navigate_up(asset_error_)) {
            thumbnails_dirty_ = true;
            selected_asset_.reset();
        }
    }
    ImGui::SameLine(0.0F, 5.0F);
    if (ui_kit_.icon_button(
            "AssetsRefresh",
            EditorIcon::refresh,
            "Refresh current folder")) {
        if (asset_browser_.refresh(asset_error_)) {
            thumbnails_dirty_ = true;
            selected_asset_.reset();
#ifdef NANE_TEAM_UI
            if (team_ui.enabled()) team_ui.show(team::Action::refresh_assets);
#endif
        }
    }
    ImGui::SameLine();
    const bool can_import =
        play_state_ == EditorPlayState::edit &&
        !import_activity_pending() &&
        asset_import_enabled_ &&
        import_worker_ != nullptr &&
        !import_worker_->failed();
    if (ui_kit_.action_button(
            "AssetsImport",
            EditorIcon::import_asset,
            "Import",
            EditorButtonStyle::secondary,
            can_import)) {
        import_dialog_requested_ = true;
    }
    if (!can_import &&
        ImGui::IsItemHovered(
            ImGuiHoveredFlags_AllowWhenDisabled)) {
        ImGui::SetTooltip(
            !asset_import_enabled_
                ? "Import requires a writable project checkout; "
                  "packaged assets are browse-only."
                : (import_worker_ != nullptr &&
                   import_worker_->failed()
                    ? "The import worker stopped after an internal "
                      "error; restart the editor."
                : (play_state_ == EditorPlayState::edit
                    ? "Wait for the current import."
                    : "Asset import is available only in Edit mode.")));
    }
    ImGui::SameLine();
    bool selected_canvas = false;
#ifdef NANE_TEAM_UI
    selected_canvas = team_ui.enabled() && selected_asset_ &&
                      selected_asset_->kind != AssetEntryKind::directory &&
                      selected_asset_->relative_display.ends_with(".nanecanvas");
#endif
    const bool can_add_selected_model =
        play_state_ == EditorPlayState::edit &&
        selected_asset_.has_value() &&
        ((selected_canvas && !sequencer_preview_active()) ||
         selected_asset_->kind == AssetEntryKind::model ||
         selected_asset_->kind == AssetEntryKind::prefab ||
         selected_asset_->kind == AssetEntryKind::audio ||
         selected_asset_->kind == AssetEntryKind::sound_cue);
    if (ui_kit_.action_button(
            "AddSelectedAsset",
            EditorIcon::add,
            "Add to Scene",
            EditorButtonStyle::primary,
            can_add_selected_model)) {
#ifdef NANE_TEAM_UI
        if (selected_canvas) {
            team_ui.canvas_path = selected_asset_->relative_display;
            team_ui.show(team::Action::center_asset);
        } else
#endif
        {
            static_cast<void>(add_model_asset_to_scene(
                scene, renderer, selected_asset_->relative_display, selected_asset_->display_name));
        }
    }
    if (!can_add_selected_model &&
        ImGui::IsItemHovered(
            ImGuiHoveredFlags_AllowWhenDisabled)) {
        ImGui::SetTooltip(
            "Select a .naneasset.json model, .naneprefab.json prefab, audio clip, or .nanecue.json Sound Cue.");
    }
    if (audio_engine_ != nullptr) {
        const bool selected_audio =
            selected_asset_.has_value() &&
            (selected_asset_->kind == AssetEntryKind::audio ||
             selected_asset_->kind == AssetEntryKind::sound_cue);
        const bool preview_active = audio_engine_->is_preview_playing();
        if (selected_audio || preview_active) {
            ImGui::SameLine();
            if (preview_active) {
                if (ui_kit_.action_button(
                        "StopAssetPreview",
                        EditorIcon::stop,
                        "Stop Preview",
                        EditorButtonStyle::secondary,
                        true)) {
                    audio_engine_->stop_preview();
                }
            } else if (ui_kit_.action_button(
                           "PlayAssetPreview",
                           EditorIcon::play,
                           "Preview",
                           EditorButtonStyle::secondary,
                           selected_audio)) {
                std::string preview_err;
                if (!audio_engine_->play_preview(
                        selected_asset_->relative_display, preview_err)) {
                    asset_error_ = std::move(preview_err);
                } else {
                    asset_error_.clear();
                }
            }
        }
    }
    if (asset_import_enabled_ && play_state_ == EditorPlayState::edit) {
        ImGui::SameLine();
        if (ui_kit_.action_button(
                "CreateSoundCueAsset",
                EditorIcon::add,
                "Sound Cue",
                EditorButtonStyle::secondary,
                selected_asset_.has_value() &&
                    selected_asset_->kind == AssetEntryKind::audio)) {
            SoundCueAsset cue{};
            cue.name = selected_asset_->display_name;
            cue.bus = AudioBusId::sfx;
            cue.avoid_repeat = true;
            cue.volume_min = 0.92F;
            cue.volume_max = 1.0F;
            cue.pitch_min = 0.95F;
            cue.pitch_max = 1.05F;
            cue.entries.push_back(SoundCueClipEntry{
                .asset_path = selected_asset_->relative_display,
                .weight = 1.0F,
                .volume_scale = 1.0F,
                .pitch_scale = 1.0F,
            });
            const std::string cue_rel_path =
                make_default_sound_cue_relative_path(cue.name);
            std::string cue_err;
            if (save_sound_cue_file(
                    cue, asset_browser_.root(), cue_rel_path, cue_err)) {
                refresh_asset_browser();
                asset_error_.clear();
                scene_file_status_ = "Created Sound Cue: " + cue_rel_path;
            } else {
                asset_error_ = std::move(cue_err);
            }
        }
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
            ImGui::SetTooltip(
                "Select an audio clip to create a randomized .nanecue.json Sound Cue.");
        }
    }
    ImGui::SameLine();
    if (ui_kit_.icon_button("AssetLayout", workspace_.asset_grid ? EditorIcon::list : EditorIcon::grid,
            workspace_.asset_grid ? "Show list" : "Show tiles")) workspace_.asset_grid = !workspace_.asset_grid;
    ImGui::SameLine();
    ImGui::TextDisabled("%s", asset_browser_.current_directory_display().data());
    if (!asset_error_.empty()) {
        ui_kit_.status_text(
            asset_error_.c_str(),
            EditorTone::danger);
    }
    if (asset_browser_.truncated()) {
        ImGui::TextColored(
            EditorUiKit::color(EditorTone::warning),
            "Directory contains more than %zu entries; "
            "the bounded view is truncated.",
            AssetBrowser::maximum_entries);
    }
    const auto entries = asset_browser_.entries();
    const std::size_t entry_count = entries.size();
    if (thumbnails_dirty_ && workspace_.asset_grid && import_worker_) {
        thumbnail_mask_ = 0;
        thumbnails_dirty_ = false;
        thumbnails::Request request{++thumbnail_revision_, asset_browser_.root(), {}};
        for (unsigned i = 0; i < std::min<std::size_t>(entries.size(), thumbnails::capacity); ++i) {
            if (entries[i].kind == AssetEntryKind::model)
                request.models.emplace_back(i, entries[i].relative_path);
        }
        if (!request.models.empty()) import_worker_->request_thumbnails(std::move(request));
    }
    ImGui::BeginChild(
        "AssetList",
        ImVec2(0.0F, -34.0F),
        ImGuiChildFlags_Borders);
    if (external_drop_ != nullptr) {
        external_drop_->minimum = ImGui::GetWindowPos();
        const ImVec2 child_size = ImGui::GetWindowSize();
        external_drop_->maximum = ImVec2{
            external_drop_->minimum.x + child_size.x,
            external_drop_->minimum.y + child_size.y,
        };
        const ImGuiViewport* const viewport =
            ImGui::GetWindowViewport();
        SDL_Window* const viewport_window =
            viewport_sdl_window(viewport);
        external_drop_->window_id =
            viewport_window != nullptr
            ? SDL_GetWindowID(viewport_window)
            : 0U;
        external_drop_->region_valid =
            external_drop_->window_id != 0U;
    }
    const float width = ImGui::GetContentRegionAvail().x;
    const float gap = ImGui::GetStyle().ItemSpacing.x;
    const int columns = workspace_.asset_grid ? std::max(1, static_cast<int>((width + gap) / (106.0F + gap))) : 1;
    const float tile_width = std::max(1.0F, std::floor((width + gap) / static_cast<float>(columns) - gap));
    const int count = static_cast<int>(entry_count);
    ImGuiListClipper clipper;
    clipper.Begin((count + columns - 1) / columns);
    while (clipper.Step()) {
        for (int index = clipper.DisplayStart * columns;
             index < std::min(count, clipper.DisplayEnd * columns); ++index) {
            if (index % columns != 0) ImGui::SameLine();
            const AssetEntry& entry =
                entries[static_cast<std::size_t>(index)];
            ImGui::PushID(index);
            const auto slot = static_cast<unsigned>(index);
            const bool preview = slot < thumbnails::capacity && (thumbnail_mask_ & (std::uint64_t{1} << slot));
            const float step = 1.0F / thumbnails::columns;
            const ImVec2 uv(static_cast<float>(slot % thumbnails::columns) * step,
                            static_cast<float>(slot / thumbnails::columns) * step);
            const char* label = entry.display_name.c_str();
#ifdef NANE_TEAM_UI
            const bool canvas = team_ui.enabled() && entry.kind != AssetEntryKind::directory &&
                                entry.relative_display.ends_with(".nanecanvas");
#else
            constexpr bool canvas = false;
#endif
            char caption[256];
            if (canvas && workspace_.asset_grid && entry.display_name.size() < sizeof(caption)) {
                const auto length = entry.display_name.size() - std::string_view(".nanecanvas").size();
                entry.display_name.copy(caption, length);
                caption[length] = '\0';
                label = caption;
            } else if (workspace_.asset_grid && entry.kind != AssetEntryKind::directory) {
                for (const std::string_view suffix : {".naneasset.json", ".nanematerial.json", ".naneprefab.json"}) {
                    if (!entry.display_name.ends_with(suffix)) continue;
                    const auto length = entry.display_name.size() - suffix.size();
                    if (length > 0 && length < sizeof(caption)) {
                        entry.display_name.copy(caption, length);
                        caption[length] = '\0';
                        label = caption;
                    }
                    break;
                }
            }
            const EditorAssetRowResult row_result =
                ui_kit_.asset_row(
                    "Asset",
                    canvas ? EditorIcon::camera : asset_icon(entry.kind),
                    label,
                    canvas ? "Canvas" : asset_kind_name(entry.kind),
                    selected_asset_ &&
                        selected_asset_->relative_path ==
                            entry.relative_path,
                    workspace_.asset_grid ? tile_width : 0.0F,
                    preview ? thumbnail_atlas_.imgui_id() : ImTextureID{}, uv, ImVec2(uv.x + step, uv.y + step));
            if (row_result.activated) {
                selected_asset_ = entry;
#ifdef NANE_TEAM_UI
                if (canvas && row_result.double_clicked) {
                    team_ui.canvas_path = entry.relative_display;
                    show_team(team::Action::open_asset);
                }
#endif
                if (row_result.double_clicked &&
                    entry.kind == AssetEntryKind::directory) {
                    pending_asset_directory_ =
                        entry.relative_path;
                } else if (row_result.double_clicked &&
                           entry.kind ==
                               AssetEntryKind::material) {
                    open_material_editor(entry.relative_path);
                } else if (row_result.double_clicked &&
                           (entry.kind ==
                                AssetEntryKind::model ||
                            entry.kind ==
                                AssetEntryKind::prefab)) {
                    static_cast<void>(add_model_asset_to_scene(
                        scene,
                        renderer,
                        entry.relative_display,
                        entry.display_name));
                } else if (row_result.double_clicked &&
                           entry.kind == AssetEntryKind::cutscene) {
                    open_cutscene_in_sequencer(scene, entry.relative_display);
                } else if (row_result.double_clicked &&
                           entry.kind == AssetEntryKind::navmesh) {
                    open_navmesh_in_panel(entry.relative_display);
                } else if (row_result.double_clicked &&
                           entry.kind == AssetEntryKind::behavior_tree) {
                    open_behavior_tree_in_panel(scene, entry.relative_display);
                } else if (row_result.double_clicked &&
                           (entry.kind == AssetEntryKind::audio ||
                            entry.kind == AssetEntryKind::sound_cue) &&
                           audio_engine_ != nullptr) {
                    std::string preview_err;
                    if (!audio_engine_->play_preview(
                            entry.relative_display, preview_err)) {
                        asset_error_ = std::move(preview_err);
                    } else {
                        asset_error_.clear();
                    }
                }
            }
            if (ImGui::BeginDragDropSource()) {
                const char* payload = "NANE_ASSET_PATH";
#ifdef NANE_TEAM_UI
                if (canvas) payload = team::asset_payload;
#endif
                ImGui::SetDragDropPayload(
                    payload,
                    entry.relative_display.c_str(),
                    entry.relative_display.size() + 1U);
                ImGui::TextUnformatted(
                    entry.relative_display.c_str());
                ImGui::EndDragDropSource();
            }
            if (ImGui::BeginPopupContextItem()) {
#ifdef NANE_TEAM_UI
                if (team_ui.enabled() && entry.kind == AssetEntryKind::directory && ImGui::MenuItem("Create Canvas...")) {
                    team_ui.canvas_path = entry.relative_display;
                    team_ui.show(team::Action::new_asset);
                }
                if (canvas) {
                    if (ImGui::MenuItem("Open Canvas")) {
                        team_ui.canvas_path = entry.relative_display;
                        show_team(team::Action::open_asset);
                    }
                    if (ImGui::MenuItem("Add to Scene", nullptr, false,
                            play_state_ == EditorPlayState::edit && !sequencer_preview_active())) {
                        team_ui.canvas_path = entry.relative_display;
                        team_ui.show(team::Action::center_asset);
                    }
                    if (ImGui::MenuItem("Delete Canvas...")) {
                        team_ui.canvas_path = entry.relative_display;
                        team_ui.show(team::Action::delete_asset);
                    }
                    ImGui::Separator();
                }
                if (team_ui.enabled() && entry.kind != AssetEntryKind::directory && ImGui::MenuItem("Add asset note")) {
                    team_ui.asset = entry.relative_display;
                    show_team(team::Action::asset);
                }
#endif
                if (entry.kind == AssetEntryKind::material &&
                    ImGui::MenuItem("Open in Material Editor")) {
                    open_material_editor(entry.relative_path);
                }
                if (entry.kind == AssetEntryKind::cutscene &&
                    ImGui::MenuItem("Open in Sequencer")) {
                    open_cutscene_in_sequencer(scene, entry.relative_display);
                }
                if (entry.kind == AssetEntryKind::navmesh &&
                    ImGui::MenuItem("Load in Navigation & AI")) {
                    open_navmesh_in_panel(entry.relative_display);
                }
                if (entry.kind == AssetEntryKind::behavior_tree &&
                    ImGui::MenuItem("Open in Navigation & AI")) {
                    open_behavior_tree_in_panel(scene, entry.relative_display);
                }
                if ((entry.kind == AssetEntryKind::audio ||
                     entry.kind == AssetEntryKind::sound_cue) &&
                    audio_engine_ != nullptr &&
                    ImGui::MenuItem("Preview Audio")) {
                    std::string preview_err;
                    if (!audio_engine_->play_preview(
                            entry.relative_display, preview_err)) {
                        asset_error_ = std::move(preview_err);
                    } else {
                        asset_error_.clear();
                    }
                }
                if ((entry.kind == AssetEntryKind::model ||
                     entry.kind == AssetEntryKind::prefab ||
                     entry.kind == AssetEntryKind::audio ||
                     entry.kind == AssetEntryKind::sound_cue) &&
                    ImGui::MenuItem("Add to Scene")) {
                    static_cast<void>(add_model_asset_to_scene(
                        scene,
                        renderer,
                        entry.relative_display,
                        entry.display_name));
                }
                ImGui::EndPopup();
            }
            ImGui::PopID();
        }
    }
#ifdef NANE_TEAM_UI
    if (team_ui.enabled() && ImGui::BeginPopupContextWindow("AssetFolder",
            ImGuiPopupFlags_MouseButtonRight | ImGuiPopupFlags_NoOpenOverItems)) {
        if (ImGui::MenuItem("Create Canvas...")) {
            team_ui.canvas_path = path_to_utf8(asset_browser_.current_directory());
            team_ui.show(team::Action::new_asset);
        }
        ImGui::EndPopup();
    }
#endif
    if (external_drop_ != nullptr && external_drop_->hover) {
        ImGui::GetWindowDrawList()->AddRect(
            external_drop_->minimum,
            external_drop_->maximum,
            ImGui::ColorConvertFloat4ToU32(
                EditorUiKit::color(EditorTone::primary)),
            2.0F,
            0,
            3.0F);
        const char* const message =
            "Drop files to import into this folder";
        const ImVec2 text_size = ImGui::CalcTextSize(message);
        const ImVec2 center{
            (external_drop_->minimum.x +
             external_drop_->maximum.x) *
                0.5F,
            (external_drop_->minimum.y +
             external_drop_->maximum.y) *
                0.5F,
        };
        ImGui::GetWindowDrawList()->AddText(
            ImVec2{
                center.x - text_size.x * 0.5F,
                center.y - text_size.y * 0.5F,
            },
            ImGui::ColorConvertFloat4ToU32(
                EditorUiKit::text_color()),
            message);
    }
    ImGui::EndChild();
    if (pending_asset_directory_) {
        if (asset_browser_.navigate_to(
                *pending_asset_directory_, asset_error_)) {
            thumbnails_dirty_ = true;
            selected_asset_.reset();
        }
        pending_asset_directory_.reset();
    }
    char asset_status[96]{};
    std::snprintf(
        asset_status,
        sizeof(asset_status),
        "%zu ITEMS  /  CACHE HIGH-WATER %zu",
        entry_count,
        asset_browser_.high_water_mark());
    ui_kit_.badge(asset_status, EditorTone::neutral);
    ImGui::SameLine();
    if (selected_asset_) {
        ui_kit_.badge(
            selected_canvas ? "Canvas" : asset_kind_name(selected_asset_->kind),
            EditorTone::info);
        ImGui::SameLine();
        ImGui::Text(
            "%s  /  %llu bytes",
            selected_asset_->relative_display.c_str(),
            static_cast<unsigned long long>(
                selected_asset_->size));
    } else {
        ImGui::TextDisabled("Select an asset for details.");
    }
    if (import_worker_ != nullptr && import_worker_->busy()) {
        ImGui::SameLine();
        ui_kit_.badge("IMPORTING", EditorTone::info);
    }
    ImGui::End();
}

bool EditorUi::draw_vegetation_preset(SceneDocument& scene, SceneNode& node) {
    auto& ui = *import_ui_;
    if (ui.preset_id != selected_node_ || ui.applied_preset != node.planting) {
        ui.preset_id = selected_node_;
        ui.preset_error.clear();
        ui.applied_preset = node.planting;
        ui.preset_draft = *node.planting;
        ui.preset_dirty = false;
    }
    auto& p = ui.preset_draft;
    auto& dirty = ui.preset_dirty;
    ui_kit_.section_header(EditorIcon::terrain, "Planting preset");
    float percent = p.density * 100.F;
    if (ImGui::SliderFloat("Density", &percent, 0.F, 100.F, "%.0f%%", ImGuiSliderFlags_AlwaysClamp)) {
        p.density = percent * .01F;
        dirty = true;
    }
    dirty |= ImGui::InputScalar("Seed", ImGuiDataType_U32, &p.seed);
    dirty |= ImGui::DragFloat2("Area center X/Z (m)", &p.center.x, 1.F);
    dirty |=
        ImGui::DragFloat2("Area size X/Z (m)", &p.extent.x, 1.F, .1F, 65536.F, "%.1f", ImGuiSliderFlags_AlwaysClamp);
    dirty |= ImGui::DragFloat2("Pattern offset X/Z (m)", &p.mask_offset.x, .5F);
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("Offsets scatter positions and clearing centers on the terrain.");
    std::size_t remove = p.clearings.size();
    for (std::size_t i = 0; i < p.clearings.size(); ++i) {
        auto& h = p.clearings[i];
        ImGui::PushID(static_cast<int>(i));
        if (ImGui::TreeNode("clearing", "%s", h.name.c_str())) {
            std::array<char, 129> label{};
            std::snprintf(label.data(), label.size(), "%s", h.name.c_str());
            if (ImGui::InputText("Name", label.data(), label.size())) {
                h.name = label.data();
                dirty = true;
            }
            dirty |= ImGui::DragFloat2("Center X/Z (m)", &h.center.x, .5F);
            dirty |= ImGui::DragFloat2("Radii X/Z (m)", &h.radii.x, .25F, .1F, 32768.F, "%.1f",
                                       ImGuiSliderFlags_AlwaysClamp);
            dirty |= ImGui::DragFloat("Rotation (deg)", &h.angle_degrees, .5F);
            const auto display = [](const std::string& s) { return s.c_str() + (s.find_last_of('/') + 1); };
            if (ImGui::BeginCombo("Flowers", h.flowers.empty() ? "None" : display(h.flowers))) {
                if (ImGui::Selectable("None", h.flowers.empty())) {
                    h.flowers.clear();
                    dirty = true;
                }
                std::vector<std::string_view> shown;
                for (const auto& patch : p.sources->patches) {
                    if (patch.cover != PlantingCover::flowers || std::ranges::find(shown, patch.asset) != shown.end())
                        continue;
                    shown.push_back(patch.asset);
                    if (ImGui::Selectable(display(patch.asset), h.flowers == patch.asset)) {
                        h.flowers = patch.asset;
                        dirty = true;
                    }
                }
                ImGui::EndCombo();
            }
            if (ImGui::Button("Remove clearing")) remove = i;
            ImGui::TreePop();
        }
        ImGui::PopID();
    }
    if (remove < p.clearings.size()) {
        p.clearings.erase(p.clearings.begin() + remove);
        dirty = true;
    }
    ImGui::BeginDisabled(p.clearings.size() >= max_planting_clearings);
    if (ImGui::Button("Add clearing")) {
        p.clearings.emplace_back();
        dirty = true;
    }
    ImGui::EndDisabled();
    ImGui::BeginDisabled(!dirty || !valid_planting_controls(p));
    const bool apply = ImGui::Button("Apply planting preset");
    ImGui::EndDisabled();
    if (!ui.preset_error.empty()) ImGui::TextWrapped("%s", ui.preset_error.c_str());
    if (!apply) return false;
    auto updated = std::make_shared<const VegetationPreset>(p);
    SceneDocument preview = scene;
    preview.node(selected_node_)->get().planting = updated;
    std::vector<SceneGpuInstance> cubes;
    std::vector<SceneModelInstance> models;
    std::vector<ScenePunctualLight> lights;
    if (preview.build_render_view(cubes, models, lights, project_services).vegetation_overflow) {
        ui.preset_error = "This planting exceeds the scene instance or candidate limit. Reduce its density or area.";
        return false;
    }
    node.planting = std::move(updated);
    return true;
}

bool EditorUi::draw_vegetation_layer(SceneNode& node) {
    auto& ui = *import_ui_;
    if (ui.layer_id != selected_node_ || ui.applied_layer != node.vegetation) {
        ui.layer_id = selected_node_;
        ui.applied_layer = node.vegetation;
        ui.layer_draft = *node.vegetation;
        ui.layer_dirty = false;
        ui.mask_error.clear();
    }
    auto& draft = ui.layer_draft;
    auto& mask = draft.mask;
    ui_kit_.section_header(EditorIcon::terrain, "Vegetation density");
    bool tiled = draft.tile_pitch > 0.0F;
    if (ImGui::Checkbox("Tiled surface", &tiled)) {
        draft.tile_pitch = tiled ? model_tile_pitch(asset_root() / path_from_utf8(node.asset_path)) : 0.0F;
        ui.layer_dirty = true;
    }
    if (tiled) {
        ui.layer_dirty |= ImGui::DragFloat("Tile pitch (m)", &draft.tile_pitch, 0.01F, 0.05F, 100.F, "%.3f", ImGuiSliderFlags_AlwaysClamp);
    } else {
        ui.layer_dirty |= ImGui::InputScalar("Candidates", ImGuiDataType_U32, &draft.candidates);
    }
    ui.layer_dirty |= ImGui::InputScalar("Seed", ImGuiDataType_U32, &draft.seed);
    ui.layer_dirty |= ImGui::DragFloat("Width (m)", &draft.width, 0.25F, 0.001F, 8192.F, "%.2f", ImGuiSliderFlags_AlwaysClamp);
    ui.layer_dirty |= ImGui::DragFloat("Depth (m)", &draft.depth, 0.25F, 0.001F, 8192.F, "%.2f", ImGuiSliderFlags_AlwaysClamp);
    if (tiled) {
        ImGui::Text("Tiles at full mask density  %u", vegetation_placement_count(draft));
    } else {
        ui.layer_dirty |= ImGui::DragFloat("Minimum plant scale", &draft.minimum_scale, 0.01F, 0.001F, 100.F, "%.3f", ImGuiSliderFlags_AlwaysClamp);
        ui.layer_dirty |= ImGui::DragFloat("Maximum plant scale", &draft.maximum_scale, 0.01F, 0.001F, 100.F, "%.3f", ImGuiSliderFlags_AlwaysClamp);
    }
    ui.layer_dirty |= ImGui::SliderFloat("Height variation", &draft.height_variation, 0.F, .8F, "%.2f");
    if (!tiled) {
        ui.layer_dirty |= ImGui::SliderFloat("Random yaw (degrees)", &draft.yaw_range_degrees, 0.F, 360.F, "%.0f");
        ui.layer_dirty |= ImGui::SliderFloat("Maximum trunk lean (degrees)", &draft.maximum_lean_degrees, 0.F, 30.F, "%.1f");
    }
    ImGui::Text("Density mask  %u x %u", mask.width, mask.height);
    if (const auto& field = draft.heightfield)
        ImGui::Text("Terrain heights  %u x %u", field->width, field->height);
    if (ImGui::Button("Import PNG...")) {
#ifdef _WIN32
        std::vector<wchar_t> path(32768);
        OPENFILENAMEW dialog{};
        dialog.lStructSize = sizeof(dialog);
        dialog.hwndOwner = static_cast<HWND>(SDL_GetPointerProperty(
            SDL_GetWindowProperties(main_window_), SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr));
        dialog.lpstrFilter = L"Density mask (*.png)\0*.png\0";
        dialog.lpstrFile = path.data();
        dialog.nMaxFile = static_cast<DWORD>(path.size());
        dialog.Flags = OFN_FILEMUSTEXIST | OFN_NOCHANGEDIR | OFN_PATHMUSTEXIST;
        if (GetOpenFileNameW(&dialog))
            ui.layer_dirty |= import_density_mask(path.data(), mask, ui.mask_error);
#endif
    }
    ImGui::SameLine();
    if (ImGui::Button("Fill mask")) {
        std::ranges::fill(mask.pixels, static_cast<std::uint8_t>(ui.brush_density));
        ui.layer_dirty = true;
    }
    if (!ui.mask_error.empty()) ImGui::TextWrapped("%s", ui.mask_error.c_str());
    ImGui::SliderInt("Brush density", &ui.brush_density, 0, 255);
    ImGui::SliderFloat("Brush radius", &ui.brush_radius, 0.01F, 0.5F, "%.2f");
    const float side = std::clamp(ImGui::GetContentRegionAvail().x, 48.F, 240.F);
    const ImVec2 origin = ImGui::GetCursorScreenPos();
    ImGui::InvisibleButton("Paint density mask", {side, side});
    const auto mouse = ImGui::GetIO().MousePos;
    if (ImGui::IsItemActive() && ImGui::IsItemHovered()) {
        ui.layer_dirty |= mask.paint((mouse.x - origin.x) / side, (mouse.y - origin.y) / side,
                                    ui.brush_radius, static_cast<std::uint8_t>(ui.brush_density));
    }
    auto* draw = ImGui::GetWindowDrawList();
    const unsigned columns = std::min(64U, mask.width), rows = std::min(64U, mask.height);
    if (ImGui::IsItemVisible()) {
        for (unsigned y = 0; y < rows; ++y) {
            for (unsigned x = 0; x < columns; ++x) {
                const auto value = mask.pixels[(y * mask.height / rows) * mask.width + x * mask.width / columns];
                draw->AddRectFilled({origin.x + x*side/columns, origin.y + y*side/rows},
                    {origin.x + (x+1)*side/columns, origin.y + (y+1)*side/rows}, IM_COL32(value, value, value, 255));
            }
        }
        if (ImGui::IsItemHovered()) draw->AddCircle(mouse, side*ui.brush_radius, IM_COL32(255, 125, 35, 255));
    }
    ImGui::TextWrapped("Black excludes plants. White uses full density. Right is +X, down is +Z.");
    const bool valid = valid_vegetation_layer(draft);
    if (!valid) ImGui::TextWrapped(tiled ? "Reduce the area or increase tile pitch to fit 100,000 tiles."
        : "Use 1 to 100,000 candidates and a minimum scale at or below the maximum.");
    ImGui::BeginDisabled(!ui.layer_dirty || !valid);
    const bool apply = ImGui::Button("Apply layer");
    ImGui::EndDisabled();
    if (apply) node.vegetation = std::make_shared<const VegetationLayer>(draft);
    return apply;
}

static bool workspace_section(const char* label, bool& expanded) {
    ImGui::SetNextItemOpen(expanded, ImGuiCond_Always);
    expanded = ImGui::CollapsingHeader(label);
    return expanded;
}

void EditorUi::draw_surface_tools(SceneDocument& scene, Renderer& renderer, FlyCamera& camera) {
    if (!workspace_section("Terrain brushes and spline meshes", workspace_.terrain_tools)) return;
    if (ImGui::Button("New terrain")) { terrain_edit_target_ = {}; terrain_canvas_ = {}; }
    ImGui::SameLine();
    if (ImGui::Button("Edit selected terrain")) {
        const auto node = scene.node(selected_node_);
        if (node && node->get().kind == SceneNodeKind::model &&
            load_terrain_canvas(asset_browser_.root(), node->get().asset_path, terrain_canvas_, asset_error_)) {
            terrain_edit_target_ = *scene.uuid(selected_node_);
            asset_error_.clear();
        }
    }
    constexpr const char* modes[]{"Raise", "Lower", "Paint"};
    constexpr const char* materials[]{"Grass", "Earth", "Rock"};
    ImGui::Combo("Brush", &terrain_brush_mode_, modes, 3);
    ImGui::SliderFloat("Patch width (m)", &terrain_canvas_.size, 1, 1024, "%.1f", ImGuiSliderFlags_AlwaysClamp);
    ImGui::SliderFloat("Brush radius (cells)", &terrain_radius_, 1, 12);
    if (terrain_brush_mode_ == 2) ImGui::Combo("Material layer", &terrain_layer_, materials, 3);
    else ImGui::SliderFloat("Height rate (m/s)", &terrain_strength_, 0.1F, 32.F);

    const float side = std::clamp(ImGui::GetContentRegionAvail().x, 64.F, 320.F);
    const auto origin = ImGui::GetCursorScreenPos();
    ImGui::InvisibleButton("Terrain brush canvas", {side, side});
    constexpr unsigned n = TerrainCanvas::cells;
    const float cell = side / n;
    const auto mouse = ImGui::GetIO().MousePos;
    if (ImGui::IsItemActive() && ImGui::IsItemHovered()) {
        terrain_canvas_.brush((mouse.x-origin.x)/cell, (mouse.y-origin.y)/cell, terrain_radius_,
            (terrain_brush_mode_ == 1 ? -1.F : 1.F) * terrain_strength_ * std::min(ImGui::GetIO().DeltaTime, 0.1F),
            terrain_brush_mode_ == 2 ? terrain_layer_ : -1);
    }
    auto* draw = ImGui::GetWindowDrawList();
    constexpr std::array<ImVec4, 3> colors{{{0.24F,0.48F,0.17F,1},{0.54F,0.36F,0.22F,1},{0.53F,0.53F,0.57F,1}}};
    for (unsigned z = 0; z < n; ++z) for (unsigned x = 0; x < n; ++x) {
        auto c = colors[terrain_canvas_.layers[z*n+x]];
        const float light = std::clamp(0.85F + (terrain_canvas_.heights[z*(n+1)+x] -
            terrain_canvas_.heights[(z+1)*(n+1)+x+1])*0.3F, 0.3F, 1.5F);
        c.x *= light; c.y *= light; c.z *= light;
        const ImVec2 p{origin.x + x*cell, origin.y + z*cell};
        draw->AddRectFilled(p, {p.x+cell+0.5F,p.y+cell+0.5F}, ImGui::GetColorU32(c));
    }
    if (ImGui::IsItemHovered()) draw->AddCircle(mouse, cell*terrain_radius_, IM_COL32_WHITE);
    const bool bake_terrain = ImGui::Button("Bake terrain");
    ImGui::SliderFloat("Spline width (m)", &ribbon_width_, 0.2F, 64.F, "%.2f", ImGuiSliderFlags_AlwaysClamp);
    const auto spline = scene.spline(selected_node_);
    ImGui::BeginDisabled(!spline);
    const bool road = ImGui::Button("Bake road");
    ImGui::SameLine();
    const bool river = ImGui::Button("Bake river");
    ImGui::EndDisabled();
    if (!bake_terrain && !road && !river) return;
    if (agent_reserved(scene, bake_terrain ? scene.find_by_uuid(terrain_edit_target_) : selected_node_)) {
        asset_error_ = "Target reserved by an agent.";
        return;
    }

    stop_sequencer_preview(scene, &renderer, &camera);
    const auto source = scene.spline(selected_node_);
    if (!bake_terrain && !source) return;
    std::string path;
    if (!bake_world_surface(asset_browser_.root(), terrain_canvas_, bake_terrain ? nullptr : &source->get(),
            ribbon_width_, river, path, asset_error_)) return;
    checkpoint_scene(scene);
    SceneNodeId id = bake_terrain ? scene.find_by_uuid(terrain_edit_target_) : SceneNodeId{};
    if (!id) id = scene.create_node(bake_terrain ? "Brush terrain" : river ? "River" : "Road",
        SceneNodeKind::model, bake_terrain ? SceneNodeId{} : selected_node_);
    if (auto node = scene.node(id)) {
        node->get().asset_path = std::move(path);
        if (!river) static_cast<void>(scene.set_collider(id, ColliderComponent{.shape = ColliderShape::triangle_mesh}));
        scene.mark_content_changed();
        if (bake_terrain) terrain_edit_target_ = *scene.uuid(id);
        static_cast<void>(select_node(scene, id));
        scene_file_status_ = "Baked " + node->get().asset_path;
    } else asset_error_ = "Scene node capacity exceeded.";
}

void EditorUi::draw_open_level_tool() {
    const auto* generator = nane_service<NaneLandscapeV1>(project_services, "nane.landscape");
    if (!workspace_section(generator ? "Open level generator" : "Import heightmap", workspace_.level_generator) ||
        !import_ui_) return;
    auto& ui = *import_ui_;
    auto& level = ui.level;
    ImGui::PushID("OpenLevel");
    ImGui::PushItemWidth(std::max(65.F, ImGui::GetContentRegionAvail().x * 0.44F));
    ImGui::InputText("Level name", ui.level_name.data(), ui.level_name.size());
    auto image_input = [&](const char* label, const char* fallback, std::string& file,
                           bool height) {
        ImGui::PushID(label);
        ImGui::TextUnformatted(label);
        ImGui::SameLine();
        if (ImGui::SmallButton("Browse...")) {
#ifdef _WIN32
            std::vector<wchar_t> path(32768);
            OPENFILENAMEW dialog{};
            dialog.lStructSize = sizeof(dialog);
            dialog.hwndOwner = static_cast<HWND>(SDL_GetPointerProperty(
                SDL_GetWindowProperties(main_window_), SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr));
            dialog.lpstrFilter = height ? L"Grayscale PNG\0*.png\0" : L"Color image\0*.png;*.jpg;*.jpeg\0";
            dialog.lpstrFile = path.data();
            dialog.nMaxFile = static_cast<DWORD>(path.size());
            dialog.Flags = OFN_FILEMUSTEXIST | OFN_NOCHANGEDIR | OFN_PATHMUSTEXIST;
            if (GetOpenFileNameW(&dialog))
                file = path_to_utf8(path.data());
#endif
        }
        if (!file.empty()) {
            ImGui::SameLine();
            if (ImGui::SmallButton("Clear"))
                file.clear();
        }
        if (file.empty())
            ImGui::TextDisabled("%s", fallback);
        else
            ImGui::TextWrapped("%s", file.c_str());
        ImGui::PopID();
    };
    level.generator = generator;
    image_input("Heightmap", level.generator ? "Generated mountain range" : "Choose a grayscale PNG",
                ui.heightmap_file, true);
    if (ui.heightmap_file.empty() && level.generator)
        ImGui::InputInt("Seed", &level.seed);
    image_input("Distant landscape color", level.generator ? "Generated from elevation and slope" : "Neutral", ui.overview_file, false);
    image_input("Near detail tile", level.generator ? "Generated neutral grain" : "Neutral", ui.detail_file, false);
    ImGui::InputInt("Max samples per side", &level.samples);
    ImGui::InputFloat("Longest side (m)", &level.width_m);
    ImGui::InputFloat("Relief (m)", &level.relief_m);
    ImGui::InputFloat("Detail tile size (m)", &level.detail_period_m);
    ImGui::InputFloat("Fade starts (m)", &level.fade_start_m);
    ImGui::InputFloat("Overview only (m)", &level.fade_end_m);
    ImGui::BeginDisabled(!asset_import_enabled_ || !import_worker_ || import_worker_->busy() ||
                         import_worker_->failed() || (!level.generator && ui.heightmap_file.empty()));
    if (ImGui::Button(generator ? "Generate new level" : "Import heightmap")) {
        level.name = ui.level_name.data();
        level.heightmap = path_from_utf8(ui.heightmap_file);
        level.overview = path_from_utf8(ui.overview_file);
        level.detail = path_from_utf8(ui.detail_file);
        AssetImportWorker::Batch batch{.options = {.asset_root = asset_browser_.root()}, .open_level = level};
        if (import_worker_->submit(std::move(batch))) {
            ui.generated_scene.clear();
            ui.level_status = "Generating terrain and collision...";
        }
    }
    ImGui::EndDisabled();
    if (!asset_import_enabled_)
        ImGui::TextWrapped("Open a writable project to generate a level.");
    if (!ui.level_status.empty())
        ImGui::TextWrapped("%s", ui.level_status.c_str());
    if (!ui.generated_scene.empty() && ImGui::Button("Open generated level")) {
        pending_open_scene_path_ = asset_browser_.root() / ui.generated_scene;
        open_requested_ = true;
    }
    ImGui::PopItemWidth();
    ImGui::PopID();
}

void EditorUi::build_landscape(
    SceneDocument& scene,
    Renderer& renderer,
    FlyCamera& camera) {
    ImGui::SetNextWindowSize(
        ImVec2(360.0F, 470.0F), ImGuiCond_FirstUseEver);
    if (!editor_panels::begin("Landscape", nullptr, panel_flags())) {
        ImGui::End();
        return;
    }
    ui_kit_.panel_header(
        EditorIcon::terrain,
        "LANDSCAPE",
        "Open levels, terrain and vegetation");
    const bool editable = play_state_ == EditorPlayState::edit;
    ImGui::BeginDisabled(!editable);

    draw_open_level_tool();
    if (workspace_section("Streaming sublevels", workspace_.streaming)) {
        for (std::size_t i = 0; i < scene.sublevels.size(); ++i) {
            const auto& level = scene.sublevels[i];
            ImGui::PushID(static_cast<int>(i));
            ImGui::TextWrapped("%s  (%.0f m)", level.scene_path.c_str(), level.radius);
            ImGui::Text("Center  %.1f, %.1f, %.1f", level.center.x, level.center.y, level.center.z);
            const bool remove = ImGui::SmallButton("Remove");
            ImGui::PopID();
            if (remove) {
                checkpoint_scene(scene);
                scene.sublevels.erase(scene.sublevels.begin() + static_cast<std::ptrdiff_t>(i));
                scene.mark_content_changed();
                break;
            }
        }
        ImGui::InputTextWithHint("Scene", "scenes/level.scene.json", sublevel_path_.data(), sublevel_path_.size());
        ImGui::DragFloat("Loading radius (m)", &sublevel_radius_, 1.F, 1.F, 100000.F, "%.1f", ImGuiSliderFlags_AlwaysClamp);
        if (ImGui::Button("Add at camera position")) {
            std::string path(sublevel_path_.data());
            std::error_code ec;
            const auto file = asset_browser_.root() / path_from_utf8(path);
            if (!valid_project_scene_relative_path(path) || !std::filesystem::is_regular_file(file, ec) ||
                std::filesystem::equivalent(file, scene_path_, ec) || scene.sublevels.size() == max_sublevels ||
                std::ranges::any_of(scene.sublevels, [&](const auto& entry) { return entry.scene_path == path; })) {
                asset_error_ = "Choose another existing scene under scenes/.";
            } else {
                checkpoint_scene(scene);
                scene.sublevels.push_back({std::move(path), camera.position(), sublevel_radius_});
                scene.mark_content_changed();
            }
        }
    }
    draw_surface_tools(scene, renderer, camera);
    ui_kit_.section_header(EditorIcon::ground, "Flat terrain");
    if (ui_kit_.begin_property_grid("FlatTerrainProperties")) {
        ui_kit_.property_row("Size X/Z");
        static_cast<void>(ImGui::DragFloat2(
            "##FlatTerrainSize",
            flat_ground_size_,
            0.5F,
            1.0F,
            8192.0F,
            "%.1f"));
        ui_kit_.property_row("Height");
        static_cast<void>(ImGui::DragFloat(
            "##FlatTerrainHeight",
            &flat_ground_height_,
            0.1F,
            -4096.0F,
            4096.0F,
            "%.2f"));
        ui_kit_.end_property_grid();
    }
    if (ui_kit_.action_button(
            "CreateFlatTerrain",
            EditorIcon::add,
            "Create flat terrain",
            EditorButtonStyle::primary,
            editable)) {
        stop_sequencer_preview(scene, &renderer, &camera);
        SceneNodeId parent{};
        if (const auto selected = scene.node(selected_node_);
            selected && selected->get().kind == SceneNodeKind::folder) {
            parent = selected_node_;
        }
        SceneDocument before = scene;
        std::string error;
        const SceneNodeId ground = create_flat_ground(
            scene,
            FlatGroundOptions{
                .parent = parent,
                .height = flat_ground_height_,
                .width = flat_ground_size_[0],
                .depth = flat_ground_size_[1],
            },
            error);
        if (ground) {
            push_undo_snapshot(std::move(before));
            selected_node_ = ground;
            hierarchy_revision_ = 0U;
            scene_file_status_ = "Created flat terrain.";
        } else {
            asset_error_ = std::move(error);
        }
    }

    const bool layers = nane_service<NaneScatterV1>(project_services, "nane.vegetation.scatter") != nullptr;
    ui_kit_.section_header(EditorIcon::model, layers ? "Vegetation scatter" : "Place individual models");
    const bool selected_model = selected_asset_.has_value() &&
        selected_asset_->kind == AssetEntryKind::model &&
        valid_scene_asset_path(selected_asset_->relative_display);
    if (selected_model) {
        ImGui::TextWrapped(
            "Asset: %s", selected_asset_->relative_display.c_str());
    } else {
        ui_kit_.status_text(
            "Select an imported *.naneasset.json model in Assets.",
            EditorTone::neutral);
    }
    if (layers)
        ImGui::Combo("Placement", &import_ui_->scatter_mode, "Procedural layer\0Individual objects\0Tiled surface\0");
    const bool tiled = layers && import_ui_->scatter_mode == 2;
    const bool procedural = layers && import_ui_->scatter_mode != 1;
    if (ui_kit_.begin_property_grid("ScatterProperties")) {
        ui_kit_.property_row(procedural ? "Layer name" : "Name prefix");
        static_cast<void>(ImGui::InputText(
            "##ScatterName",
            scatter_name_prefix_.data(),
            scatter_name_prefix_.size()));
        if (!tiled) {
            ui_kit_.property_row(procedural ? "Candidates" : "Count");
            ImGui::DragScalar("##ScatterCount", ImGuiDataType_U32, &scatter_count_, 1.0F);
            scatter_count_ = std::clamp(scatter_count_, 1U, procedural ? max_vegetation_candidates : maximum_scatter_instances);
        }
        ui_kit_.property_row("Seed");
        static_cast<void>(ImGui::InputScalar(
            "##ScatterSeed", ImGuiDataType_U32, &scatter_seed_));
        ui_kit_.property_row("Center X/Y/Z");
        static_cast<void>(ImGui::DragFloat3(
            "##ScatterCenter", scatter_center_, 0.1F));
        ui_kit_.property_row("Area X/Z");
        static_cast<void>(ImGui::DragFloat2(
            "##ScatterArea",
            scatter_size_,
            0.5F,
            0.1F,
            8192.0F,
            "%.1f"));
        if (!tiled) {
            ui_kit_.property_row("Scale min/max");
            ImGui::DragFloat2("##ScatterScale", scatter_scale_, 0.01F, 0.01F, 100.0F, "%.2f");
        }
        ui_kit_.end_property_grid();
    }
    const bool can_scatter = editable && selected_model &&
        (tiled || scatter_scale_[0] <= scatter_scale_[1]);
    if (ui_kit_.action_button(
            "ScatterVegetation",
            EditorIcon::add,
            procedural ? "Create vegetation layer" : "Scatter selected model",
            EditorButtonStyle::secondary,
            can_scatter) &&
        selected_asset_) {
        SceneTransform base_transform{};
        std::string error;
        if (!procedural && !renderer.prepare_editor_model(
                asset_browser_.root(),
                selected_asset_->relative_display,
                base_transform,
                error)) {
            asset_error_ = error.empty()
                ? "Model preparation started; retry scatter when it completes."
                : std::move(error);
        } else {
            stop_sequencer_preview(scene, &renderer, &camera);
            SceneNodeId parent{};
            if (const auto selected = scene.node(selected_node_);
                selected && selected->get().kind == SceneNodeKind::folder) {
                parent = selected_node_;
            }
            SceneDocument before = scene;
            if (procedural) {
                const float pitch = tiled ? model_tile_pitch(asset_root() / selected_asset_->relative_path) : 0.0F;
                const auto id = create_vegetation_layer(scene, scatter_name_prefix_.data(), selected_asset_->relative_display,
                    parent, {scatter_center_[0], scatter_center_[1], scatter_center_[2]},
                    {.candidates = scatter_count_, .seed = scatter_seed_, .width = scatter_size_[0],
                     .depth = scatter_size_[1], .minimum_scale = tiled ? 1.0F : scatter_scale_[0],
                     .maximum_scale = tiled ? 1.0F : scatter_scale_[1], .tile_pitch = pitch}, error);
                if (id) {
                    push_undo_snapshot(std::move(before));
                    static_cast<void>(select_node(scene, id));
                    scene_file_status_ = "Vegetation layer created. Edit the density mask in Inspector.";
                } else asset_error_ = std::move(error);
            } else {
                const bool scattered = scatter_model_instances(
                    scene,
                    ModelScatterOptions{
                        .asset_path = selected_asset_->relative_display,
                        .name_prefix = scatter_name_prefix_.data(),
                        .parent = parent,
                        .base_transform = base_transform,
                        .center_x = scatter_center_[0],
                        .height = scatter_center_[1],
                        .center_z = scatter_center_[2],
                        .width = scatter_size_[0],
                        .depth = scatter_size_[1],
                        .minimum_scale = scatter_scale_[0],
                        .maximum_scale = scatter_scale_[1],
                        .count = scatter_count_,
                        .seed = scatter_seed_,
                    },
                    scatter_created_,
                    error);
                if (scattered) {
                    push_undo_snapshot(std::move(before));
                    hierarchy_revision_ = 0U;
                    scene_file_status_ =
                        "Scattered " + std::to_string(scatter_created_.size()) +
                        " model instances.";
                } else {
                    asset_error_ = std::move(error);
                }
            }
        }
    }
    ImGui::EndDisabled();
    if (!editable) {
        ui_kit_.badge("LOCKED DURING PLAY", EditorTone::warning);
    }
    ImGui::End();
}

void EditorUi::refresh_asset_browser() noexcept {
    thumbnails_dirty_ = true;
    std::string ignored_error;
    if (asset_browser_.refresh(ignored_error) && selected_asset_) {
        bool still_present = false;
        for (const AssetEntry& entry : asset_browser_.entries()) {
            if (entry.relative_path == selected_asset_->relative_path) {
                still_present = true;
                break;
            }
        }
        if (!still_present) {
            selected_asset_.reset();
        }
    }
}

bool EditorUi::save_node_as_prefab(
    SceneDocument& scene,
    const SceneNodeId root_id,
    const std::string_view custom_relative_path,
    const bool zero_root_translation,
    const bool attach_instance,
    std::string& saved_relative_path,
    std::string& error) {
    error.clear();
    saved_relative_path.clear();
    if (play_state_ != EditorPlayState::edit) {
        error = "Prefabs can be saved only in Edit mode.";
        return false;
    }
    const auto node_opt = scene.node(root_id);
    if (!node_opt) {
        error = "Select a valid scene node before saving a prefab.";
        return false;
    }
    if (asset_browser_.root().empty()) {
        error = "The configured asset root is unavailable.";
        return false;
    }

    std::string target_path;
    if (!custom_relative_path.empty()) {
        target_path = std::string(custom_relative_path);
    } else if (const auto existing_inst = scene.prefab_instance(root_id);
               existing_inst &&
               existing_inst->get().is_prefab_root &&
               valid_prefab_asset_path(existing_inst->get().path_view())) {
        target_path = std::string(existing_inst->get().path_view());
    } else {
        target_path = make_default_prefab_relative_path(node_opt->get().name);
    }

    if (!save_prefab_file(
            scene,
            root_id,
            asset_browser_.root(),
            target_path,
            error,
            PrefabSaveOptions{
                .zero_root_translation = zero_root_translation,
            })) {
        return false;
    }

    if (attach_instance) {
        checkpoint_scene(scene);
        std::vector<SceneHierarchyRow> rows;
        rows.reserve(scene.size());
        scene.build_hierarchy_rows(rows, {}, SceneHierarchyScope::all);
        bool in_subtree = false;
        std::uint32_t root_depth = 0U;
        std::optional<std::uint32_t> nested_prefab_depth{};
        for (const SceneHierarchyRow& row : rows) {
            if (!in_subtree) {
                if (row.id == root_id) {
                    in_subtree = true;
                    root_depth = row.depth;
                    if (const auto u = scene.uuid(row.id)) {
                        PrefabInstanceComponent inst{};
                        if (inst.set_path(target_path)) {
                            inst.source_node_uuid = *u;
                            inst.is_prefab_root = true;
                            static_cast<void>(
                                scene.set_prefab_instance(row.id, inst));
                        }
                    }
                }
                continue;
            }
            if (row.depth <= root_depth) {
                break;
            }
            if (nested_prefab_depth && row.depth > *nested_prefab_depth) {
                continue;
            }
            nested_prefab_depth.reset();
            if (const auto child_inst = scene.prefab_instance(row.id);
                child_inst && child_inst->get().is_prefab_root) {
                nested_prefab_depth = row.depth;
                continue;
            }
            if (const auto u = scene.uuid(row.id)) {
                PrefabInstanceComponent inst{};
                if (inst.set_path(target_path)) {
                    inst.source_node_uuid = *u;
                    inst.is_prefab_root = false;
                    static_cast<void>(
                        scene.set_prefab_instance(row.id, inst));
                }
            }
        }
    }

    refresh_asset_browser();
    asset_error_.clear();
    saved_relative_path = target_path;
    scene_file_status_ = "Saved prefab: " + target_path;
    return true;
}

bool EditorUi::instantiate_prefab_in_scene(
    SceneDocument& scene,
    Renderer& renderer,
    const std::string_view relative_path,
    const PrefabInstantiateOptions& options,
    PrefabInstantiateResult& result,
    std::string& error) {
    error.clear();
    result = {};
    if (play_state_ != EditorPlayState::edit) {
        error = "Prefabs can be instantiated only in Edit mode.";
        return false;
    }
    if (asset_browser_.root().empty()) {
        error = "The configured asset root is unavailable.";
        return false;
    }

    SceneDocument snapshot = scene;
    if (!instantiate_prefab_file(
            scene,
            asset_browser_.root(),
            relative_path,
            options,
            result,
            error)) {
        return false;
    }

    std::vector<SceneHierarchyRow> rows;
    rows.reserve(scene.size());
    scene.build_hierarchy_rows(rows, {}, SceneHierarchyScope::all);
    bool in_subtree = false;
    std::uint32_t root_depth = 0U;
    for (const SceneHierarchyRow& row : rows) {
        if (!in_subtree) {
            if (row.id == result.root_id) {
                in_subtree = true;
                root_depth = row.depth;
            } else {
                continue;
            }
        } else if (row.depth <= root_depth) {
            break;
        }
        if (const auto created_node = scene.node(row.id);
            created_node && created_node->get().kind == SceneNodeKind::model &&
            valid_scene_asset_path(created_node->get().asset_path)) {
            SceneTransform unused_transform{};
            std::string prep_error;
            static_cast<void>(renderer.prepare_editor_model(
                asset_browser_.root(),
                created_node->get().asset_path,
                unused_transform,
                prep_error));
        }
    }

    push_undo_snapshot(std::move(snapshot));
    static_cast<void>(select_node(scene, result.root_id));
    asset_error_.clear();
    scene_file_status_ = "Instantiated prefab: " + std::string(relative_path);
    return true;
}

bool EditorUi::add_model_asset_to_scene(
    SceneDocument& scene,
    Renderer& renderer,
    const std::string_view relative_path,
    const std::string_view display_name) {
    if (!pending_model_path_.empty()) {
        asset_error_ = "A model is already being prepared. Wait for it to finish.";
        return false;
    }
    if (play_state_ != EditorPlayState::edit) {
        asset_error_ =
            "Models can be added to the scene only in Edit mode.";
        return false;
    }
    if (valid_prefab_asset_path(relative_path)) {
        stop_sequencer_preview(scene, &renderer, nullptr);
        SceneNodeId parent{};
        if (const auto selected = scene.node(selected_node_);
            selected && selected->get().kind == SceneNodeKind::folder) {
            parent = selected_node_;
        }
        PrefabInstantiateResult prefab_result{};
        std::string prefab_error;
        if (!instantiate_prefab_in_scene(
                scene,
                renderer,
                relative_path,
                PrefabInstantiateOptions{.parent = parent},
                prefab_result,
                prefab_error)) {
            asset_error_ = std::move(prefab_error);
            return false;
        }
        return true;
    }
    if (!relative_path.empty() &&
        valid_audio_asset_reference(relative_path)) {
        if (relative_path.ends_with(".nanecue.json")) {
            SoundCueAsset validated_cue{};
            if (!load_sound_cue_file(
                    asset_browser_.root(),
                    relative_path,
                    validated_cue,
                    asset_error_)) {
                return false;
            }
        } else {
            std::filesystem::path resolved_audio{};
            std::filesystem::path source_rel{};
            std::string resolved_name{};
            bool stream_recommended = false;
            if (!resolve_sandboxed_audio_file(
                    asset_browser_.root(),
                    relative_path,
                    resolved_audio,
                    source_rel,
                    resolved_name,
                    stream_recommended,
                    asset_error_)) {
                return false;
            }
        }
        std::string_view emitter_name = display_name;
        if (emitter_name.empty()) {
            const std::size_t sep = relative_path.find_last_of('/');
            emitter_name = relative_path.substr(
                sep == std::string_view::npos ? 0U : sep + 1U);
        }
        for (const std::string_view suffix : {
                 std::string_view{".naneaudio.json"},
                 std::string_view{".nanecue.json"},
                 std::string_view{".wav"},
                 std::string_view{".ogg"},
                 std::string_view{".flac"}}) {
            if (emitter_name.ends_with(suffix)) {
                emitter_name.remove_suffix(suffix.size());
                break;
            }
        }
        if (emitter_name.empty() ||
            emitter_name.size() > max_scene_node_name_bytes) {
            emitter_name = "Audio Emitter";
        }
        stop_sequencer_preview(scene, &renderer, nullptr);
        SceneNodeId parent{};
        if (const auto selected = scene.node(selected_node_);
            selected && selected->get().kind == SceneNodeKind::folder) {
            parent = selected_node_;
        }
        if (agent_reserved(scene, parent)) { asset_error_ = "Parent reserved by an agent."; return false; }
        checkpoint_scene(scene);
        const SceneNodeId emitter = scene.create_node(
            std::string(emitter_name), SceneNodeKind::folder, parent);
        if (!emitter) {
            asset_error_ =
                "Unable to create the audio emitter node; scene capacity may be exhausted.";
            return false;
        }
        AudioSourceComponent src{};
        static_cast<void>(src.set_path(relative_path));
        static_cast<void>(scene.set_audio_source(emitter, src));
        selected_node_ = emitter;
        name_buffer_node_ = {};
        asset_error_.clear();
        scene_file_status_ =
            "Added audio source to scene: " + std::string(relative_path);
        return true;
    }
    if (!valid_scene_asset_path(relative_path)) {
        asset_error_ =
            "Only an imported .naneasset.json model can be added "
            "to the scene.";
        return false;
    }
    stop_sequencer_preview(scene, &renderer, nullptr);

    try {
        std::error_code filesystem_error;
        const std::filesystem::path canonical_root =
            std::filesystem::weakly_canonical(
                asset_browser_.root(), filesystem_error);
        if (filesystem_error || canonical_root.empty()) {
            asset_error_ =
                "The configured asset root is unavailable.";
            return false;
        }
        const std::filesystem::path relative =
            path_from_utf8(relative_path);
        std::filesystem::path component_path = canonical_root;
        for (const auto& component : relative) {
            component_path /= component;
            const auto status =
                std::filesystem::symlink_status(
                    component_path, filesystem_error);
            if (filesystem_error) {
                asset_error_ =
                    "Unable to inspect the selected model path.";
                return false;
            }
            if (std::filesystem::is_symlink(status)) {
                asset_error_ =
                    "Symbolic links are not followed for scene models.";
                return false;
            }
        }
        const std::filesystem::path canonical_asset =
            std::filesystem::weakly_canonical(
                canonical_root / relative, filesystem_error);
        if (filesystem_error) {
            asset_error_ =
                "The selected model asset is unavailable.";
            return false;
        }
        const std::filesystem::path rooted_relative =
            std::filesystem::relative(
                canonical_asset,
                canonical_root,
                filesystem_error);
        if (filesystem_error ||
            path_escapes_asset_root(rooted_relative) ||
            !std::filesystem::is_regular_file(
                canonical_asset, filesystem_error) ||
            filesystem_error) {
            asset_error_ =
                "The selected model is outside Assets or inaccessible.";
            return false;
        }

        constexpr std::string_view manifest_suffix =
            ".naneasset.json";
        std::string_view name = display_name;
        if (name.empty()) {
            const std::size_t separator =
                relative_path.find_last_of('/');
            name = relative_path.substr(
                separator == std::string_view::npos
                    ? 0U
                    : separator + 1U);
        }
        if (name.ends_with(manifest_suffix)) {
            name.remove_suffix(manifest_suffix.size());
        }
        if (name.empty() ||
            name.size() > max_scene_node_name_bytes ||
            name.find('\0') != std::string_view::npos) {
            name = "Model";
        }

        SceneTransform recommended_transform{};
        if (!renderer.prepare_editor_model(
                asset_browser_.root(),
                relative_path,
                recommended_transform,
                asset_error_)) {
            if (asset_error_.empty() && renderer.assets_pending()) {
                pending_model_path_ = relative_path;
                pending_model_name_ = name;
                pending_model_parent_ = selected_node_;
                scene_file_status_ = "Preparing model...";
                return true;
            }
            return false;
        }

        SceneNodeId parent{};
        if (const auto selected = scene.node(selected_node_);
            selected &&
            selected->get().kind == SceneNodeKind::folder) {
            parent = selected_node_;
        }
        if (agent_reserved(scene, parent)) { asset_error_ = "Parent reserved by an agent."; return false; }
        checkpoint_scene(scene);
        const SceneNodeId model = scene.create_node(
            std::string(name), SceneNodeKind::model, parent);
        if (!model) {
            asset_error_ =
                "Unable to create the model node; "
                "the scene capacity may be exhausted.";
            return false;
        }
        const auto node = scene.node(model);
        if (!node) {
            static_cast<void>(scene.destroy_subtree(model));
            asset_error_ =
                "The new model node became invalid.";
            return false;
        }
        node->get().asset_path = std::string(relative_path);
        // Store the source-space centering explicitly in the scene so
        // reloading the document preserves the exact placement.
        node->get().transform = recommended_transform;
        scene.mark_content_changed();
        selected_node_ = model;
        name_buffer_node_ = {};
        asset_error_.clear();
        scene_file_status_ =
            "Added model to scene: " +
            std::string(relative_path);
        return true;
    } catch (const std::exception&) {
        asset_error_ =
            "Unable to add the model because its path is invalid.";
        return false;
    }
}

void EditorUi::process_import_pipeline() {
    if (import_worker_ == nullptr || import_ui_ == nullptr) {
        return;
    }
    std::vector<AssetImportUiState::Completion> completed;
    if (!import_worker_->drain(completed)) {
        return;
    }

    std::erase_if(completed,[&](const auto& item) {
        if (!item.generated_scene) return false;
        import_ui_->generated_scene=*item.generated_scene;
        import_ui_->level_status=item.error ? item.error->message :
            "Created " + path_to_utf8(*item.generated_scene);
        return true;
    });
    thumbnails_dirty_ = true;
    if (completed.empty()) {
        static_cast<void>(asset_browser_.refresh(asset_error_));
        return;
    }
    import_ui_->completions = std::move(completed);
    import_ui_->results_window_open = true;
    std::size_t succeeded = 0U;
    for (const auto& completion : import_ui_->completions) {
        if (completion.result) {
            ++succeeded;
        } else if (completion.error) {
            std::cerr << "Asset import failed: '" << path_to_utf8(completion.source)
                      << "': " << completion.error->message
                      << " [" << path_to_utf8(completion.error->path) << "]\n";
        }
    }
    import_ui_->status =
        "Import completed: " + std::to_string(succeeded) +
        " succeeded, " +
        std::to_string(
            import_ui_->completions.size() - succeeded) +
        " failed.";
    if (asset_browser_.refresh(asset_error_)) {
        thumbnails_dirty_ = true;
        selected_asset_.reset();
    }
}

void EditorUi::queue_import_sources(
    std::vector<std::filesystem::path> sources) {
    if (import_ui_ == nullptr) {
        return;
    }
    if (play_state_ != EditorPlayState::edit ||
        !asset_import_enabled_) {
        asset_error_ =
            !asset_import_enabled_
            ? "Packaged assets are browse-only; import requires "
              "a project checkout."
            : "Asset import is available only in Edit mode.";
        return;
    }
    if (import_worker_ == nullptr || import_worker_->failed()) {
        asset_error_ =
            "The asset import worker is unavailable; restart the editor.";
        return;
    }
    if (sources.size() > maximum_import_sources) {
        sources.resize(maximum_import_sources);
        import_ui_->status =
            "The import batch was truncated to 128 source files.";
    } else {
        import_ui_->status.clear();
    }
    import_ui_->sources = std::move(sources);
    import_ui_->destination_directory =
        asset_browser_.current_directory();
    import_ui_->source_path.fill('\0');
    import_ui_->import_popup_requested = true;
}

bool EditorUi::import_activity_pending() const noexcept {
    return (import_worker_ != nullptr && import_worker_->busy()) ||
        (import_ui_ != nullptr &&
         (import_ui_->import_popup_requested ||
          import_ui_->import_popup_open));
}

void EditorUi::build_import_window() {
    if (import_ui_ == nullptr || import_worker_ == nullptr) {
        return;
    }
    if (import_ui_->import_popup_requested) {
        ImGui::OpenPopup("Import Assets");
        import_ui_->import_popup_requested = false;
    }

    import_ui_->import_popup_open = ImGui::BeginPopupModal(
        "Import Assets",
        nullptr,
        ImGuiWindowFlags_AlwaysAutoResize);
    if (!import_ui_->import_popup_open) {
        return;
    }

    ui_kit_.panel_header(
        EditorIcon::import_asset,
        "IMPORT ASSETS",
        "FBX, OBJ, glTF/GLB, DAE, PLY, STL, 3DS, images and audio (.wav/.ogg/.flac)");
    ui_kit_.badge(
        path_to_utf8(
            import_ui_->destination_directory).c_str(),
        EditorTone::neutral);
    ImGui::SetNextItemWidth(620.0F);
    static_cast<void>(ImGui::InputTextWithHint(
        "##SourcePath",
        "Absolute source path...",
        import_ui_->source_path.data(),
        import_ui_->source_path.size()));
    ImGui::SameLine();
    if (ui_kit_.icon_button(
            "AddImportSource",
            EditorIcon::add,
            "Add source path")) {
        const std::string_view source_text(
            import_ui_->source_path.data());
        if (source_text.empty()) {
            import_ui_->status = "Enter a source file path.";
        } else if (import_ui_->sources.size() >=
                   maximum_import_sources) {
            import_ui_->status =
                "An import batch is limited to 128 source files.";
        } else {
            const std::filesystem::path source =
                path_from_utf8(source_text);
            const bool duplicate = std::ranges::any_of(
                import_ui_->sources,
                [&source](const std::filesystem::path& existing) {
                    return existing == source;
                });
            if (!duplicate) {
                import_ui_->sources.push_back(source);
            }
            import_ui_->source_path.fill('\0');
            import_ui_->status.clear();
        }
    }
    ImGui::TextDisabled(
        "Paste a path here, or drop files directly into the Assets list.");

    ImGui::BeginChild(
        "ImportSourceList",
        ImVec2(720.0F, 220.0F),
        ImGuiChildFlags_Borders);
    std::optional<std::size_t> remove_source;
    for (std::size_t index = 0U;
         index < import_ui_->sources.size();
         ++index) {
        const std::filesystem::path& source =
            import_ui_->sources[index];
        ImGui::PushID(static_cast<int>(index));
        const bool supported = asset_source_is_supported(source);
        ui_kit_.badge(
            supported ? "READY" : "UNSUPPORTED",
            supported
                ? EditorTone::success
                : EditorTone::danger);
        ImGui::SameLine();
        ImGui::TextWrapped(
            "%s", path_to_utf8(source).c_str());
        ImGui::SameLine();
        if (ImGui::SmallButton("Remove")) {
            remove_source = index;
        }
        ImGui::PopID();
    }
    ImGui::EndChild();
    if (remove_source) {
        import_ui_->sources.erase(
            import_ui_->sources.begin() +
            static_cast<std::ptrdiff_t>(*remove_source));
    }

    const bool all_sources_supported =
        !import_ui_->sources.empty() &&
        std::ranges::all_of(
            import_ui_->sources,
            [](const std::filesystem::path& source) {
                return asset_source_is_supported(source);
            });
    const bool can_submit =
        play_state_ == EditorPlayState::edit &&
        asset_import_enabled_ &&
        !import_worker_->failed() &&
        !import_worker_->busy() &&
        all_sources_supported;
    if (ui_kit_.action_button(
            "SubmitImport",
            EditorIcon::import_asset,
            "Import",
            EditorButtonStyle::primary,
            can_submit)) {
        AssetImportWorker::Batch batch{
            .sources = import_ui_->sources,
            .options =
                ImportAssetOptions{
                    .asset_root = asset_browser_.root(),
                    .destination_directory =
                        import_ui_->destination_directory,
                },
        };
        if (import_worker_->submit(std::move(batch))) {
            import_ui_->status =
                "Import queued. Source parsing runs outside "
                "the render thread.";
            import_ui_->sources.clear();
            import_ui_->import_popup_open = false;
            ImGui::CloseCurrentPopup();
        } else {
            import_ui_->status =
                import_worker_->failed()
                ? "The asset import worker stopped after an internal "
                  "error. Restart the editor before importing again."
                : "The bounded import queue is full.";
        }
    }
    ImGui::SameLine();
    if (ui_kit_.action_button(
            "CancelImport",
            EditorIcon::stop,
            "Cancel",
            EditorButtonStyle::quiet)) {
        import_ui_->sources.clear();
        import_ui_->status.clear();
        import_ui_->import_popup_open = false;
        ImGui::CloseCurrentPopup();
    }
    if (!import_ui_->status.empty()) {
        ui_kit_.status_text(
            import_ui_->status.c_str(),
            can_submit
                ? EditorTone::neutral
                : EditorTone::warning);
    }
    ImGui::EndPopup();
}

void EditorUi::build_import_results() {
    if (import_ui_ == nullptr ||
        !import_ui_->results_window_open) {
        return;
    }
    ImGui::SetNextWindowSize(
        ImVec2(680.0F, 420.0F), ImGuiCond_FirstUseEver);
    if (editor_panels::begin(
            "Import Results",
            &import_ui_->results_window_open)) {
        ui_kit_.panel_header(
            EditorIcon::import_asset,
            "IMPORT RESULTS",
            "Cooked assets and diagnostics");
        ui_kit_.status_text(
            import_ui_->status.c_str(),
            EditorTone::info);
        for (std::size_t completion_index = 0U;
             completion_index < import_ui_->completions.size();
             ++completion_index) {
            const auto& completion =
                import_ui_->completions[completion_index];
            ImGui::PushID(
                static_cast<int>(completion_index));
            ImGui::SeparatorText(
                path_to_utf8(
                    completion.source.filename()).c_str());
            ImGui::TextWrapped(
                "Source: %s",
                path_to_utf8(completion.source).c_str());
            if (completion.error) {
                ImGui::TextColored(
                    EditorUiKit::color(EditorTone::danger),
                    "Failed: %s",
                    completion.error->message.c_str());
                if (!completion.error->path.empty()) {
                    ImGui::TextWrapped(
                        "Path: %s",
                        path_to_utf8(
                            completion.error->path).c_str());
                }
                ImGui::PopID();
                continue;
            }
            if (!completion.result) {
                ImGui::TextDisabled("No import result.");
                ImGui::PopID();
                continue;
            }
            ImGui::TextWrapped(
                "Primary: %s",
                path_to_utf8(
                    completion.result->primary_asset).c_str());
            for (std::size_t file_index = 0U;
                 file_index < completion.result->files.size();
                 ++file_index) {
                const ImportedAssetFile& file =
                    completion.result->files[file_index];
                ImGui::PushID(static_cast<int>(file_index));
                ImGui::BulletText(
                    "%s: %s",
                    imported_asset_kind_name(file.kind),
                    path_to_utf8(
                        file.relative_path).c_str());
                if (file.kind == ImportedAssetKind::material) {
                    ImGui::SameLine();
                    if (ImGui::SmallButton("Open")) {
                        open_material_editor(file.relative_path);
                    }
                }
                ImGui::PopID();
            }
            for (const std::string& warning :
                 completion.result->warnings) {
                ImGui::TextColored(
                    EditorUiKit::color(EditorTone::warning),
                    "Warning: %s",
                    warning.c_str());
            }
            ImGui::PopID();
        }
    }
    ImGui::End();
}

void EditorUi::open_material_editor(
    const std::filesystem::path& relative_path) {
    if (material_editor_ == nullptr) {
        return;
    }
    if (material_editor_->loaded &&
        material_editor_->relative_path == relative_path) {
        workspace_.panels.material = true;
        return;
    }
    if (material_editor_->loaded &&
        material_editor_->dirty &&
        material_editor_->relative_path != relative_path) {
        workspace_.panels.material = true;
        material_editor_->error =
            "Save or revert the current material before opening another.";
        return;
    }
    std::string error;
    if (!load_material_document(
            asset_browser_.root(),
            relative_path,
            *material_editor_,
            error)) {
        material_editor_->loaded = false;
        material_editor_->error =
            "Unable to open material: " + error;
    }
    workspace_.panels.material = true;
}

bool EditorUi::inspect_material(
    const std::filesystem::path& relative_path,
    MaterialEditorSnapshot& snapshot,
    std::string& error) const {
    MaterialEditorUiState state;
    if (!load_material_document(
            asset_browser_.root(), relative_path, state, error)) {
        return false;
    }
    snapshot = make_material_snapshot(state);
    return true;
}

bool EditorUi::set_material_tessellation(
    const std::filesystem::path& relative_path,
    MaterialTessellation tessellation,
    MaterialEditorSnapshot& snapshot,
    std::string& error) {
    if (play_state_ != EditorPlayState::edit) {
        error = "Material authoring is locked during Play.";
        return false;
    }
    if (material_editor_ != nullptr && material_editor_->dirty &&
        material_editor_->relative_path == relative_path.lexically_normal()) {
        error = "The material has unsaved edits in Material Editor.";
        return false;
    }
    if (tessellation.enabled_flag > 1U ||
        tessellation.up_facing_only > 1U ||
        tessellation.max_steps < 4U || tessellation.max_steps > 64U ||
        !std::isfinite(tessellation.displacement_scale) ||
        tessellation.displacement_scale < 0.0F ||
        tessellation.displacement_scale > 10'000.0F ||
        !std::isfinite(tessellation.displacement_center) ||
        tessellation.displacement_center < 0.0F ||
        tessellation.displacement_center > 1.0F ||
        !std::isfinite(tessellation.target_edge_pixels) ||
        tessellation.target_edge_pixels < 1.0F ||
        tessellation.target_edge_pixels > 1024.0F ||
        !std::isfinite(tessellation.maximum_factor) ||
        tessellation.maximum_factor < 1.0F ||
        tessellation.maximum_factor > 64.0F ||
        !std::isfinite(tessellation.normal_threshold) ||
        tessellation.normal_threshold < -1.0F ||
        tessellation.normal_threshold > 1.0F ||
        !std::isfinite(tessellation.uv_edge_fade) ||
        tessellation.uv_edge_fade < 0.0F ||
        tessellation.uv_edge_fade > 0.5F) {
        error = "SPOM material settings are outside the supported ranges.";
        return false;
    }

    MaterialEditorUiState state;
    if (!load_material_document(
            asset_browser_.root(), relative_path, state, error)) {
        return false;
    }
    if (!state.has_displacement_texture) {
        error = "SPOM requires a displacement texture.";
        return false;
    }
    state.tessellation = tessellation;
    state.dirty = true;
    if (!save_material_document(state, asset_browser_.root(), error)) {
        return false;
    }
    snapshot = make_material_snapshot(state);
    saved_material_update_ = make_saved_material_update(state);
    if (material_editor_ != nullptr && material_editor_->loaded &&
        material_editor_->relative_path == state.relative_path) {
        *material_editor_ = std::move(state);
    }
    return true;
}

void EditorUi::build_material_editor() {
    if (material_editor_ == nullptr ||
        !workspace_.panels.material) {
        return;
    }
    ImGui::SetNextWindowSize(
        ImVec2(430.0F, 520.0F), ImGuiCond_FirstUseEver);
    bool keep_open = workspace_.panels.material;
    if (editor_panels::begin("Material Editor", &keep_open, panel_flags())) {
        ui_kit_.panel_header(
            EditorIcon::material,
            "MATERIAL EDITOR",
            "PBR textures and silhouette parallax occlusion mapping");
        if (!material_editor_->loaded) {
            ui_kit_.empty_state(
                EditorIcon::material,
                "No material loaded",
                "Open a material from Asset Library");
            if (!material_editor_->error.empty()) {
                ui_kit_.status_text(
                    material_editor_->error.c_str(),
                    EditorTone::danger);
            }
        } else {
            ui_kit_.badge(
                material_editor_->dirty ? "UNSAVED" : "SAVED",
                material_editor_->dirty
                    ? EditorTone::warning
                    : EditorTone::success);
            ImGui::SameLine();
            ImGui::Text(
                "%s",
                path_to_utf8(
                    material_editor_->relative_path).c_str());
            const bool editable =
                play_state_ == EditorPlayState::edit;
            ImGui::BeginDisabled(!editable);
            bool changed = false;
            if (ui_kit_.begin_property_grid(
                    "MaterialEditorProperties")) {
                ui_kit_.property_row("Name");
                changed |= ImGui::InputText(
                    "##MaterialName",
                    material_editor_->name.data(),
                    material_editor_->name.size());
                ui_kit_.property_row("Base color");
                changed |= ImGui::ColorEdit4(
                    "##MaterialBaseColor",
                    &material_editor_->material.base_color.x);
                ui_kit_.property_row("Metallic");
                changed |= ImGui::SliderFloat(
                    "##MaterialMetallic",
                    &material_editor_->material.metallic,
                    0.0F,
                    1.0F,
                    "%.2f");
                ui_kit_.property_row("Roughness");
                changed |= ImGui::SliderFloat(
                    "##MaterialRoughness",
                    &material_editor_->material.roughness,
                    minimum_pbr_roughness,
                    1.0F,
                    "%.2f");
                ui_kit_.property_row("Occlusion");
                changed |= ImGui::SliderFloat(
                    "##MaterialOcclusion",
                    &material_editor_->material.ambient_occlusion,
                    0.0F,
                    1.0F,
                    "%.2f");
                ui_kit_.property_row("Shoe contact sound");
                changed |= ImGui::InputTextWithHint("##ShoeContactSound", "audio/steps.wav",
                    material_editor_->shoe_contact_sound.data(), material_editor_->shoe_contact_sound.size());
                ui_kit_.property_row("IOR");
                changed |= ImGui::DragFloat(
                    "##MaterialIor", &material_editor_->material.ior, 0.01F,
                    1.0F, std::numeric_limits<float>::max(), "%.6g",
                    ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_NoRoundToFormat);
                ui_kit_.property_row("Shading model");
                ImGui::BeginDisabled(material_editor_->material.model == MaterialModel::gpu_grass);
                if (ImGui::BeginCombo(
                        "##MaterialModel", to_token(material_editor_->material.model).data())) {
                    for (const auto model : {
                             MaterialModel::standard,
                             MaterialModel::unlit,
                             MaterialModel::subsurface}) {
                        if (ImGui::Selectable(
                                to_token(model).data(), material_editor_->material.model == model)) {
                            changed |= material_editor_->material.model != model;
                            material_editor_->material.model = model;
                            if (model == MaterialModel::subsurface) {
                                if (material_editor_->material.subsurface_profile ==
                                    SubsurfaceProfile::none) {
                                    const bool thin_foliage =
                                        (material_editor_->document.contains("double_sided") &&
                                         material_editor_->document["double_sided"].is_boolean() &&
                                         material_editor_->document["double_sided"].get<bool>()) ||
                                        (material_editor_->document.contains("alpha_mode") &&
                                         material_editor_->document["alpha_mode"].is_string() &&
                                         material_editor_->document["alpha_mode"] == "mask");
                                    material_editor_->material.subsurface_profile = thin_foliage
                                        ? SubsurfaceProfile::foliage
                                        : SubsurfaceProfile::medium;
                                }
                                if (material_editor_->material.subsurface_strength <= 0.0F) {
                                    material_editor_->material.subsurface_strength = 0.70F;
                                }
                            }
                        }
                    }
                    ImGui::EndCombo();
                }
                ImGui::EndDisabled();
                if (material_editor_->material.model == MaterialModel::subsurface) {
                    ui_kit_.property_row("SSS profile");
                    if (ImGui::BeginCombo(
                            "##MaterialSubsurfaceProfile",
                            to_token(material_editor_->material.subsurface_profile).data())) {
                        for (const auto profile : {
                                 SubsurfaceProfile::none,
                                 SubsurfaceProfile::narrow,
                                 SubsurfaceProfile::medium,
                                 SubsurfaceProfile::wide,
                                 SubsurfaceProfile::foliage,
                                 SubsurfaceProfile::skin}) {
                            if (ImGui::Selectable(
                                    to_token(profile).data(),
                                    material_editor_->material.subsurface_profile == profile)) {
                                changed |= material_editor_->material.subsurface_profile != profile;
                                material_editor_->material.subsurface_profile = profile;
                            }
                        }
                        ImGui::EndCombo();
                    }
                    ui_kit_.property_row("SSS strength");
                    changed |= ImGui::SliderFloat(
                        "##MaterialSubsurfaceStrength",
                        &material_editor_->material.subsurface_strength,
                        0.0F,
                        1.0F,
                        "%.2f");
                }
                ui_kit_.property_row("Alpha mode");
                const bool gpu_grass =
                    material_editor_->material.model == MaterialModel::gpu_grass;
                ImGui::BeginDisabled(gpu_grass);
                if (ImGui::BeginCombo(
                        "##MaterialAlphaMode",
                        to_token(material_editor_->alpha_mode).data())) {
                    for (const auto alpha_mode : {
                             MaterialAlphaMode::opaque,
                             MaterialAlphaMode::mask,
                             MaterialAlphaMode::blend}) {
                        if (ImGui::Selectable(
                                to_token(alpha_mode).data(),
                                material_editor_->alpha_mode == alpha_mode)) {
                            if (material_editor_->alpha_mode != alpha_mode) {
                                material_editor_->alpha_mode = alpha_mode;
                                if (alpha_mode == MaterialAlphaMode::blend) {
                                    material_editor_->double_sided = true;
                                } else {
                                    material_editor_->glass = false;
                                }
                                if (alpha_mode == MaterialAlphaMode::mask) {
                                    material_editor_->tessellation.enabled_flag = 0U;
                                }
                                changed = true;
                            }
                        }
                    }
                    ImGui::EndCombo();
                }
                if (material_editor_->alpha_mode == MaterialAlphaMode::mask) {
                    ui_kit_.property_row("Alpha cutoff");
                    changed |= ImGui::SliderFloat(
                        "##MaterialAlphaCutoff",
                        &material_editor_->alpha_cutoff,
                        0.0F,
                        1.0F,
                        "%.2f");
                }
                ui_kit_.property_row("Glass dielectric");
                if (ImGui::Checkbox(
                        "##MaterialGlass", &material_editor_->glass)) {
                    if (material_editor_->glass) {
                        material_editor_->alpha_mode = MaterialAlphaMode::blend;
                        material_editor_->double_sided = true;
                    }
                    changed = true;
                }
                ImGui::EndDisabled();
                ui_kit_.property_row("Double sided");
                changed |= ImGui::Checkbox(
                    "##MaterialDoubleSided", &material_editor_->double_sided);
                ui_kit_.property_row("AO in M/R texture");
                changed |= ImGui::Checkbox(
                    "##MaterialPackedAo", &material_editor_->packed_ao);
                ui_kit_.end_property_grid();
            }
            ui_kit_.section_header(
                EditorIcon::environment,
                "Silhouette Parallax Occlusion Mapping (SPOM)");
            if (!material_editor_->has_displacement_texture) {
                ImGui::SameLine();
                ui_kit_.badge("NO HEIGHT MAP", EditorTone::warning);
            }
            ImGui::BeginDisabled(
                !material_editor_->has_displacement_texture ||
                material_editor_->material.model == MaterialModel::gpu_grass ||
                material_editor_->alpha_mode == MaterialAlphaMode::mask);
            if (ui_kit_.begin_property_grid(
                    "MaterialTessellationProperties")) {
                bool enabled =
                    material_editor_->tessellation.enabled_flag != 0U &&
                    material_editor_->tessellation.maximum_factor > 1.F;
                ui_kit_.property_row("Enabled");
                if (ImGui::Checkbox("##TessellationEnabled", &enabled)) {
                    material_editor_->tessellation.enabled_flag =
                        enabled ? 1U : 0U;
                    if (enabled && material_editor_->tessellation.maximum_factor <= 1.F)
                        material_editor_->tessellation.maximum_factor = MaterialTessellation{}.maximum_factor;
                    changed = true;
                }
                ui_kit_.property_row("Displacement (m)");
                changed |= ImGui::SliderFloat(
                    "##TessellationScale",
                    &material_editor_->tessellation.displacement_scale,
                    0.0F, 0.5F, "%.3f m");
                ui_kit_.property_row("Height midpoint");
                changed |= ImGui::SliderFloat(
                    "##TessellationCenter",
                    &material_editor_->tessellation.displacement_center,
                    0.0F, 1.0F, "%.3f");
                ui_kit_.property_row("Maximum ray steps");
                int steps = static_cast<int>(material_editor_->tessellation.max_steps);
                if (ImGui::SliderInt("##SpomMaxSteps", &steps, 4, 64)) {
                    material_editor_->tessellation.max_steps = static_cast<std::uint32_t>(steps);
                    changed = true;
                }
                bool up_facing_only =
                    material_editor_->tessellation.up_facing_only != 0U;
                ui_kit_.property_row("Up-facing only");
                if (ImGui::Checkbox(
                        "##TessellationUpFacingOnly",
                        &up_facing_only)) {
                    material_editor_->tessellation.up_facing_only =
                        up_facing_only ? 1U : 0U;
                    changed = true;
                }
                ui_kit_.property_row("Normal threshold");
                changed |= ImGui::SliderFloat(
                    "##TessellationNormalThreshold",
                    &material_editor_->tessellation.normal_threshold,
                    -1.0F, 1.0F, "%.2f");
                ui_kit_.property_row("UV edge fade");
                changed |= ImGui::SliderFloat(
                    "##TessellationUvEdgeFade",
                    &material_editor_->tessellation.uv_edge_fade,
                    0.0F, 0.25F, "%.3f");
                ui_kit_.end_property_grid();
            }
            ImGui::EndDisabled();
            ImGui::TextWrapped(
                "Height midpoint anchors the relief to the mesh. Maximum ray steps controls detail at "
                "grazing angles. UV edge fade tapers relief at the outer bounds of the material.");
            if (changed) {
                material_editor_->material =
                    sanitize_pbr_material(
                        material_editor_->material);
                material_editor_->dirty = true;
                material_editor_->status =
                    "Unsaved material changes.";
                saved_material_update_ = make_saved_material_update(*material_editor_);
            }

            if (ui_kit_.action_button(
                    "SaveMaterial",
                    EditorIcon::save,
                    "Save",
                    EditorButtonStyle::primary)) {
                std::string error;
                if (!save_material_document(
                        *material_editor_,
                        asset_browser_.root(),
                        error)) {
                    material_editor_->error =
                        "Save failed: " + error;
                } else {
                    saved_material_update_ =
                        make_saved_material_update(*material_editor_);
                }
            }
            ImGui::SameLine();
            if (ui_kit_.action_button(
                    "RevertMaterial",
                    EditorIcon::revert,
                    "Revert",
                    EditorButtonStyle::secondary)) {
                const std::filesystem::path relative =
                    material_editor_->relative_path;
                std::string error;
                if (!load_material_document(
                        asset_browser_.root(),
                        relative,
                        *material_editor_,
                        error)) {
                    material_editor_->error =
                        "Revert failed: " + error;
                } else {
                    saved_material_update_ =
                        make_saved_material_update(*material_editor_);
                }
            }
            ImGui::EndDisabled();
            if (!editable) {
                ui_kit_.badge(
                    "LOCKED DURING PLAY",
                    EditorTone::warning);
            }

            ui_kit_.section_header(
                EditorIcon::environment,
                "Texture References");
            const nlohmann::json& textures =
                material_editor_->document.at("textures");
            if (textures.empty()) {
                ui_kit_.empty_state(
                    EditorIcon::environment,
                    "No textures",
                    "This material uses factors only");
            } else {
                for (const auto& [semantic, reference] :
                     textures.items()) {
                    if (ui_kit_.begin_property_grid(
                            semantic.c_str())) {
                        ui_kit_.property_row(
                            semantic.c_str());
                        ImGui::TextWrapped(
                            "%s",
                            reference.get_ref<
                                const std::string&>().c_str());
                        ui_kit_.end_property_grid();
                    }
                }
            }
            if (!material_editor_->error.empty()) {
                ui_kit_.status_text(
                    material_editor_->error.c_str(),
                    EditorTone::danger);
            } else if (!material_editor_->status.empty()) {
                ui_kit_.status_text(
                    material_editor_->status.c_str(),
                    material_editor_->dirty
                        ? EditorTone::warning
                        : EditorTone::success);
            }
        }
    }
    ImGui::End();

    if (!keep_open) {
        if (material_editor_->dirty) {
            workspace_.panels.material = true;
            material_editor_->close_confirmation_requested = true;
        } else {
            workspace_.panels.material = false;
        }
    }
    if (material_editor_->close_confirmation_requested) {
        ImGui::OpenPopup("Discard material changes?");
        material_editor_->close_confirmation_requested = false;
    }
    if (ImGui::BeginPopupModal(
            "Discard material changes?",
            nullptr,
            ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::TextUnformatted(
            "The material has unsaved changes.");
        if (ImGui::Button("Save and close")) {
            std::string error;
            if (save_material_document(
                    *material_editor_,
                    asset_browser_.root(),
                    error)) {
                saved_material_update_ =
                    make_saved_material_update(*material_editor_);
                workspace_.panels.material = false;
                ImGui::CloseCurrentPopup();
            } else {
                material_editor_->error =
                    "Save failed: " + error;
            }
        }
        ImGui::SameLine();
        if (ImGui::Button("Discard")) {
            const std::filesystem::path relative =
                material_editor_->relative_path;
            std::string error;
            if (load_material_document(
                    asset_browser_.root(),
                    relative,
                    *material_editor_,
                    error)) {
                workspace_.panels.material = false;
                ImGui::CloseCurrentPopup();
            } else {
                material_editor_->error =
                    "Discard failed: " + error;
                workspace_.panels.material = true;
            }
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel")) {
            workspace_.panels.material = true;
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
}

void EditorUi::build_audio_input_panel() {
    if (audio_input_ui_ == nullptr || !workspace_.panels.audio_input) {
        return;
    }
    ImGui::SetNextWindowSize(
        ImVec2(420.0F, 560.0F), ImGuiCond_FirstUseEver);
    if (!editor_panels::begin("Audio & Input", &workspace_.panels.audio_input, panel_flags())) {
        ImGui::End();
        return;
    }
    ui_kit_.panel_header(
        EditorIcon::play,
        "AUDIO & INPUT",
        "5-bus mixer, brickwall limiter, and rebindable input actions");

    ui_kit_.section_header(EditorIcon::play, "Audio Mixer");
    if (audio_engine_ != nullptr && audio_engine_->initialized()) {
        const AudioEngineTelemetry telem = audio_engine_->telemetry();
        ui_kit_.badge(
            telem.hardware_output_active ? "WASAPI 48 kHz" : "HEADLESS MIXER",
            telem.hardware_output_active
                ? EditorTone::success
                : EditorTone::warning);
        ImGui::SameLine();
        char voice_badge[64]{};
        std::snprintf(
            voice_badge,
            sizeof(voice_badge),
            "VOICES %u/%zu  STREAMS %u/%zu",
            telem.active_voice_count,
            AudioEngine::max_voices,
            telem.active_stream_count,
            AudioEngine::max_stream_slots);
        ui_kit_.badge(voice_badge, EditorTone::info);
        ImGui::SameLine();
        char limiter_badge[48]{};
        if (telem.master_limiter_gain < 0.995F) {
            const float gr_db =
                20.0F * std::log10(std::max(telem.master_limiter_gain, 1.0e-4F));
            std::snprintf(
                limiter_badge,
                sizeof(limiter_badge),
                "LIMITER %.1f dB",
                gr_db);
            ui_kit_.badge(limiter_badge, EditorTone::warning);
        } else {
            ui_kit_.badge("LIMITER IDLE", EditorTone::neutral);
        }

        const double resident_mb =
            static_cast<double>(telem.resident_pcm_bytes) /
            (1024.0 * 1024.0);
        const double peak_mb =
            static_cast<double>(telem.resident_pcm_high_water_bytes) /
            (1024.0 * 1024.0);
        ImGui::TextDisabled(
            "Clip cache: %zu clips (%.2f MB / %.2f MB high-water)",
            telem.resident_clip_count,
            resident_mb,
            peak_mb);

        if (audio_engine_->is_preview_playing()) {
            ImGui::SameLine();
            if (ImGui::SmallButton("Stop Preview")) {
                audio_engine_->stop_preview();
            }
        }

        constexpr std::array<std::pair<AudioBusId, const char*>, audio_bus_count>
            bus_labels{{
                {AudioBusId::master, "Master"},
                {AudioBusId::music, "Music"},
                {AudioBusId::sfx, "SFX"},
                {AudioBusId::voice, "Voice"},
                {AudioBusId::ui, "UI"},
            }};
        if (ImGui::BeginTable(
                "AudioBusMixerTable",
                4,
                ImGuiTableFlags_BordersInnerH |
                    ImGuiTableFlags_RowBg |
                    ImGuiTableFlags_SizingStretchProp)) {
            ImGui::TableSetupColumn(
                "Bus", ImGuiTableColumnFlags_WidthFixed, 64.0F);
            ImGui::TableSetupColumn(
                "Mute", ImGuiTableColumnFlags_WidthFixed, 42.0F);
            ImGui::TableSetupColumn(
                "Gain", ImGuiTableColumnFlags_WidthStretch, 1.2F);
            ImGui::TableSetupColumn(
                "Peak L/R", ImGuiTableColumnFlags_WidthStretch, 0.9F);
            ImGui::TableHeadersRow();

            for (std::size_t idx = 0U; idx < bus_labels.size(); ++idx) {
                const auto [bus_id, label] = bus_labels[idx];
                const AudioBusSnapshot& snap = telem.buses[idx];
                ImGui::PushID(static_cast<int>(idx));
                ImGui::TableNextRow();
                ImGui::TableSetColumnIndex(0);
                ImGui::AlignTextToFramePadding();
                ImGui::TextUnformatted(label);

                ImGui::TableSetColumnIndex(1);
                bool muted = snap.muted;
                if (ImGui::Checkbox("##Mute", &muted)) {
                    audio_engine_->set_bus_muted(bus_id, muted);
                }

                ImGui::TableSetColumnIndex(2);
                ImGui::SetNextItemWidth(-FLT_MIN);
                float volume = snap.volume;
                if (ImGui::SliderFloat(
                        "##Gain",
                        &volume,
                        0.0F,
                        2.0F,
                        "%.2f",
                        ImGuiSliderFlags_AlwaysClamp)) {
                    audio_engine_->set_bus_volume(bus_id, volume);
                }

                ImGui::TableSetColumnIndex(3);
                const float peak =
                    std::clamp(std::max(snap.peak_left, snap.peak_right), 0.0F, 1.0F);
                char peak_label[32]{};
                std::snprintf(
                    peak_label,
                    sizeof(peak_label),
                    "%.2f (%u)",
                    std::max(snap.peak_left, snap.peak_right),
                    snap.active_voices);
                ImGui::ProgressBar(peak, ImVec2(-FLT_MIN, 0.0F), peak_label);
                ImGui::PopID();
            }
            ImGui::EndTable();
        }
    } else {
        ui_kit_.status_text(
            "Audio engine is unavailable in this session.",
            EditorTone::warning);
    }

    ImGui::Spacing();
    ui_kit_.section_header(EditorIcon::camera, "Input Actions & Gamepad");
    if (input_actions_ != nullptr) {
        if (audio_input_ui_->capturing_action.has_value() &&
            audio_input_ui_->capture_mode ==
                AudioInputUiState::CaptureMode::gamepad_button) {
            const GamepadButton pressed_button =
                input_actions_->consume_last_pressed_gamepad_button();
            if (pressed_button != GamepadButton::none) {
                const InputAction action = *audio_input_ui_->capturing_action;
                ActionBinding edited = input_actions_->binding(action);
                edited.gamepad_button = pressed_button;
                input_actions_->set_binding(action, edited);
                audio_input_ui_->capturing_action.reset();
                audio_input_ui_->capture_mode =
                    AudioInputUiState::CaptureMode::none;
                audio_input_ui_->status =
                    "Bound " + std::string(input_action_display_name(action)) +
                    " to gamepad " + std::string(to_token(pressed_button)) + ".";
            }
        } else {
            static_cast<void>(
                input_actions_->consume_last_pressed_gamepad_button());
        }

        const GamepadState& gp = input_actions_->gamepad_state();
        ui_kit_.badge(
            gp.connected ? "GAMEPAD CONNECTED" : "NO CONTROLLER",
            gp.connected ? EditorTone::success : EditorTone::neutral);
        ImGui::SameLine();
        ImGui::TextDisabled(
            "LS (%.2f, %.2f)  RS (%.2f, %.2f)",
            gp.left_stick.x,
            gp.left_stick.y,
            gp.right_stick.x,
            gp.right_stick.y);

        if (ui_kit_.begin_property_grid("InputGamepadProperties")) {
            ui_kit_.property_row("Context");
            const InputContext current_ctx = input_actions_->context();
            if (ImGui::BeginCombo(
                    "##InputContextCombo", to_token(current_ctx).data())) {
                for (const InputContext candidate : {
                         InputContext::gameplay,
                         InputContext::secondary,
                         InputContext::ui,
                         InputContext::cutscene}) {
                    if (ImGui::Selectable(
                            to_token(candidate).data(),
                            current_ctx == candidate)) {
                        input_actions_->set_context(candidate);
                    }
                }
                ImGui::EndCombo();
            }

            GamepadConfig gp_cfg = input_actions_->gamepad_config();
            bool cfg_changed = false;
            ui_kit_.property_row("Deadzone inner");
            cfg_changed |= ImGui::SliderFloat(
                "##GpInnerDz",
                &gp_cfg.stick_inner_deadzone,
                0.0F,
                0.6F,
                "%.2f",
                ImGuiSliderFlags_AlwaysClamp);
            ui_kit_.property_row("Deadzone outer");
            cfg_changed |= ImGui::SliderFloat(
                "##GpOuterDz",
                &gp_cfg.stick_outer_deadzone,
                std::max(0.65F, gp_cfg.stick_inner_deadzone + 0.05F),
                1.0F,
                "%.2f",
                ImGuiSliderFlags_AlwaysClamp);
            ui_kit_.property_row("Look speed");
            cfg_changed |= ImGui::SliderFloat(
                "##GpLookSpeed",
                &gp_cfg.look_speed_pixels_per_sec,
                120.0F,
                2400.0F,
                "%.0f px/s",
                ImGuiSliderFlags_AlwaysClamp);
            ui_kit_.property_row("Invert look Y");
            cfg_changed |= ImGui::Checkbox(
                "##GpInvertY", &gp_cfg.invert_look_y);
            ui_kit_.property_row("Vibration");
            cfg_changed |= ImGui::Checkbox(
                "##GpVibration", &gp_cfg.vibration_enabled);
            if (cfg_changed) {
                input_actions_->set_gamepad_config(gp_cfg);
            }
            ui_kit_.property_row("Rumble test");
            if (ImGui::SmallButton("Pulse Rumble")) {
                input_actions_->trigger_rumble(0.65F, 0.85F, 0.35F);
            }
            ui_kit_.end_property_grid();
        }

        if (audio_input_ui_->capturing_action.has_value()) {
            const std::string prompt =
                "Listening for " +
                std::string(input_action_display_name(
                    *audio_input_ui_->capturing_action)) +
                " (Esc to cancel, Backspace/Del to clear)...";
            ui_kit_.status_text(prompt.c_str(), EditorTone::info);
            ImGui::SameLine();
            if (ImGui::SmallButton("Cancel")) {
                audio_input_ui_->capturing_action.reset();
                audio_input_ui_->capture_mode =
                    AudioInputUiState::CaptureMode::none;
            }
        }

        std::array<BindingConflict, 16U> conflicts{};
        const std::size_t conflict_count =
            input_actions_->detect_conflicts(conflicts);
        if (conflict_count > 0U) {
            const BindingConflict& first = conflicts[0];
            const std::string shared_label =
                first.shared_key != InputKey::none
                    ? std::string(to_token(first.shared_key))
                    : std::string(to_token(first.shared_gamepad));
            const std::string warning_msg =
                "Binding conflict (" + std::to_string(conflict_count) + "): " +
                std::string(input_action_display_name(first.first)) + " & " +
                std::string(input_action_display_name(first.second)) +
                " share '" + shared_label + "' in " +
                std::string(to_token(first.shared_context)) + ".";
            ui_kit_.status_text(warning_msg.c_str(), EditorTone::warning);
        }

        if (!audio_input_ui_->error.empty()) {
            ui_kit_.status_text(
                audio_input_ui_->error.c_str(), EditorTone::danger);
        } else if (!audio_input_ui_->status.empty()) {
            ui_kit_.status_text(
                audio_input_ui_->status.c_str(), EditorTone::neutral);
        }

        if (ImGui::Button("Save Bindings")) {
            std::string save_err;
            const std::filesystem::path bindings_path =
                asset_browser_.root() / "config" / "input_bindings.json";
            if (save_input_bindings_file(
                    bindings_path, *input_actions_, save_err)) {
                audio_input_ui_->error.clear();
                audio_input_ui_->status =
                    "Saved config/input_bindings.json.";
            } else {
                audio_input_ui_->error = std::move(save_err);
            }
        }
        ImGui::SameLine();
        if (ImGui::Button("Reset Defaults")) {
            input_actions_->reset_bindings_to_default();
            audio_input_ui_->capturing_action.reset();
            audio_input_ui_->capture_mode =
                AudioInputUiState::CaptureMode::none;
            audio_input_ui_->error.clear();
            audio_input_ui_->status = "Restored default bindings.";
        }

        if (ImGui::BeginTable(
                "InputBindingsTable",
                4,
                ImGuiTableFlags_BordersInnerH |
                    ImGuiTableFlags_RowBg |
                    ImGuiTableFlags_SizingStretchProp)) {
            ImGui::TableSetupColumn("Action", ImGuiTableColumnFlags_WidthStretch, 1.2F);
            ImGui::TableSetupColumn("Primary", ImGuiTableColumnFlags_WidthStretch, 0.9F);
            ImGui::TableSetupColumn("Secondary", ImGuiTableColumnFlags_WidthStretch, 0.9F);
            ImGui::TableSetupColumn("Gamepad", ImGuiTableColumnFlags_WidthStretch, 0.95F);
            ImGui::TableHeadersRow();

            for (std::size_t idx = 0U; idx < input_action_count; ++idx) {
                const auto action = static_cast<InputAction>(idx);
                const ActionBinding bind = input_actions_->binding(action);
                ImGui::PushID(static_cast<int>(idx));
                ImGui::TableNextRow();

                ImGui::TableSetColumnIndex(0);
                ImGui::AlignTextToFramePadding();
                ImGui::TextUnformatted(input_action_display_name(action).data());

                const auto rebind_button =
                    [&](const char* const id_suffix,
                        const std::string_view token,
                        const AudioInputUiState::CaptureMode mode,
                        const char* const listening_text) {
                        const bool is_listening =
                            audio_input_ui_->capturing_action == action &&
                            audio_input_ui_->capture_mode == mode;
                        std::string btn_label = is_listening
                            ? std::string(listening_text)
                            : std::string(token);
                        btn_label += id_suffix;
                        if (ImGui::Button(
                                btn_label.c_str(), ImVec2(-FLT_MIN, 0.0F))) {
                            audio_input_ui_->capturing_action = action;
                            audio_input_ui_->capture_mode = mode;
                            static_cast<void>(
                                input_actions_
                                    ->consume_last_pressed_gamepad_button());
                        }
                    };

                ImGui::TableSetColumnIndex(1);
                rebind_button(
                    "##PrimaryBind",
                    to_token(bind.primary_key),
                    AudioInputUiState::CaptureMode::primary_key,
                    "[Key...]");

                ImGui::TableSetColumnIndex(2);
                rebind_button(
                    "##SecondaryBind",
                    to_token(bind.secondary_key),
                    AudioInputUiState::CaptureMode::secondary_key,
                    "[Key...]");

                ImGui::TableSetColumnIndex(3);
                rebind_button(
                    "##GamepadBind",
                    to_token(bind.gamepad_button),
                    AudioInputUiState::CaptureMode::gamepad_button,
                    "[Pad...]");

                ImGui::PopID();
            }
            ImGui::EndTable();
        }
    }
    ImGui::End();
}

void EditorUi::build_animation_gameplay_panel(
    SceneDocument& scene,
    Renderer& renderer) {
    if (!workspace_.panels.animation_gameplay) {
        return;
    }
    ImGui::SetNextWindowSize(
        ImVec2(420.0F, 560.0F), ImGuiCond_FirstUseEver);
    if (!editor_panels::begin(
            "Animation & Gameplay", &workspace_.panels.animation_gameplay, panel_flags())) {
        ImGui::End();
        return;
    }
    ui_kit_.panel_header(
        EditorIcon::play,
        "ANIMATION & GAMEPLAY",
        "Skeletal runtime, gameplay behaviors, variables, and save/load");

    const bool play_active =
        play_state_ != EditorPlayState::edit &&
        gameplay_session_ != nullptr &&
        gameplay_session_->active();
    const AnimatorRuntimeSystem* const anim_rt = play_active
        ? &gameplay_session_->animator_runtime()
        : edit_animator_preview_;

    char anim_count_str[24]{};
    char gp_count_str[24]{};
    char skinned_count_str[24]{};
    char hp_str[32]{};
    std::snprintf(
        anim_count_str,
        sizeof(anim_count_str),
        "%u",
        scene.animators().size());
    std::snprintf(
        gp_count_str,
        sizeof(gp_count_str),
        "%u",
        scene.gameplays().size());
    std::snprintf(
        skinned_count_str,
        sizeof(skinned_count_str),
        "%u",
        renderer.skinning_active_node_count());
    if (play_active) {
        const GameplayWorld& gw = gameplay_session_->gameplay_world();
        std::snprintf(
            hp_str,
            sizeof(hp_str),
            "%.0f / %.0f",
            gw.player_health(),
            gw.player_max_health());
    } else {
        std::snprintf(hp_str, sizeof(hp_str), "Edit");
    }

    if (ImGui::BeginTable(
            "AnimGameplayMetrics",
            4,
            ImGuiTableFlags_SizingStretchSame)) {
        ImGui::TableNextColumn();
        ui_kit_.metric_card(
            "AnimCountCard", "ANIMATORS", anim_count_str, EditorTone::info);
        ImGui::TableNextColumn();
        ui_kit_.metric_card(
            "SkinnedCard",
            "SKINNED",
            skinned_count_str,
            EditorTone::success);
        ImGui::TableNextColumn();
        ui_kit_.metric_card(
            "GameplayCountCard", "GAMEPLAY", gp_count_str, EditorTone::primary);
        ImGui::TableNextColumn();
        ui_kit_.metric_card(
            "PlayerHpCard", "PLAYER HP", hp_str, EditorTone::neutral);
        ImGui::EndTable();
    }

    ui_kit_.section_header(EditorIcon::save, "Save / Load Game State");
    ui_kit_.badge(
        play_active ? "F5 QUICKSAVE / SHIFT+F9 QUICKLOAD" : "START PLAY FOR SAVE/LOAD",
        play_active ? EditorTone::success : EditorTone::neutral);
    ImGui::SetNextItemWidth(-FLT_MIN);
    static_cast<void>(ImGui::InputText(
        "##SaveSlotPathInput",
        save_slot_path_buf_.data(),
        save_slot_path_buf_.size()));

    if (ui_kit_.action_button(
            "SaveGameStateButton",
            EditorIcon::save,
            "Save Game",
            EditorButtonStyle::secondary,
            play_active)) {
        pending_quick_save_path_ = std::string(save_slot_path_buf_.data());
    }
    ImGui::SameLine();
    if (ui_kit_.action_button(
            "LoadGameStateButton",
            EditorIcon::folder,
            "Load Game",
            EditorButtonStyle::secondary,
            play_active)) {
        pending_quick_load_path_ = std::string(save_slot_path_buf_.data());
    }
    if (!save_load_error_.empty()) {
        ui_kit_.status_text(save_load_error_.c_str(), EditorTone::danger);
    } else if (!save_load_status_.empty()) {
        ui_kit_.status_text(save_load_status_.c_str(), EditorTone::success);
    }

    ui_kit_.section_header(EditorIcon::cube, "Gameplay Runtime");
    if (play_active) {
        const GameplayWorld& gw = gameplay_session_->gameplay_world();
        char entity_badge[48]{};
        std::snprintf(
            entity_badge,
            sizeof(entity_badge),
            "%zu ENTITIES",
            gw.entity_count());
        ui_kit_.badge(entity_badge, EditorTone::info);

        const auto vars = gw.variables();
        if (!vars.empty()) {
            if (ImGui::BeginTable(
                    "GameplayVariablesTable",
                    2,
                    ImGuiTableFlags_BordersInnerH |
                        ImGuiTableFlags_SizingStretchProp)) {
                ImGui::TableSetupColumn("Variable", ImGuiTableColumnFlags_WidthStretch);
                ImGui::TableSetupColumn("Value", ImGuiTableColumnFlags_WidthFixed, 90.0F);
                ImGui::TableHeadersRow();
                for (const auto& [var_name, var_value] : vars) {
                    ImGui::TableNextRow();
                    ImGui::TableSetColumnIndex(0);
                    ImGui::TextUnformatted(var_name.c_str());
                    ImGui::TableSetColumnIndex(1);
                    ImGui::Text("%.2f", var_value);
                }
                ImGui::EndTable();
            }
        } else {
            ui_kit_.status_text(
                "No gameplay variables recorded yet.", EditorTone::neutral);
        }

        if (gw.event_log_count() > 0U) {
            ui_kit_.section_header(EditorIcon::play, "Gameplay Events");
            for (std::size_t i = 0U; i < gw.event_log_count(); ++i) {
                const std::string_view entry = gw.event_log_entry(i);
                ui_kit_.status_text(
                    std::string(entry).c_str(), EditorTone::neutral);
            }
        }
    } else {
        ui_kit_.status_text(
            "Enter Play (F5) to simulate patrol, triggers, doors, pickups, and Save/Load.",
            EditorTone::neutral);
    }

    ui_kit_.section_header(EditorIcon::play, "Animation Events");
    if (anim_rt != nullptr && anim_rt->event_log_count() > 0U) {
        for (std::size_t i = 0U; i < anim_rt->event_log_count(); ++i) {
            const std::string_view entry = anim_rt->event_log_entry(i);
            ui_kit_.status_text(
                std::string(entry).c_str(), EditorTone::neutral);
        }
    } else {
        ui_kit_.status_text(
            "No recent animation events.", EditorTone::neutral);
    }

    ImGui::End();
}

void EditorUi::build_ui_localization_panel(
    SceneDocument& /*scene*/,
    Renderer& /*renderer*/) {
    if (!workspace_.panels.ui_localization) {
        return;
    }
    ImGui::SetNextWindowSize(
        ImVec2(420.0F, 520.0F), ImGuiCond_FirstUseEver);
    if (!editor_panels::begin("UI & Localization", &workspace_.panels.ui_localization, panel_flags())) {
        ImGui::End();
        return;
    }
    ui_kit_.panel_header(
        EditorIcon::eye,
        "UI & LOCALIZATION",
        "HUD layout, resolution scaling, language switcher, and dialogues");

    if (gameplay_session_ == nullptr) {
        ui_kit_.status_text(
            "Gameplay session host is unavailable.", EditorTone::warning);
        ImGui::End();
        return;
    }

    ui_kit_.section_header(EditorIcon::eye, "Game UI Config");
    GameUiConfig cfg = gameplay_session_->game_ui().config();
    bool cfg_changed = false;
    if (ui_kit_.begin_property_grid("GameUiConfigGrid")) {
        ui_kit_.property_row("Start main menu");
        cfg_changed |= ImGui::Checkbox("##UiStartMainMenu", &cfg.start_in_main_menu);

        ui_kit_.property_row("Auto pause (Esc)");
        cfg_changed |= ImGui::Checkbox("##UiAutoPause", &cfg.auto_pause_enabled);

        ui_kit_.property_row("Default HUD");
        cfg_changed |= ImGui::Checkbox("##UiShowHud", &cfg.show_default_hud);

        ui_kit_.property_row("Crosshair");
        cfg_changed |= ImGui::Checkbox("##UiShowCrosshair", &cfg.show_crosshair);

        ui_kit_.property_row("Show FPS");
        cfg_changed |= ImGui::Checkbox("##UiShowFps", &cfg.show_fps);

        ui_kit_.property_row("Subtitles");
        cfg_changed |= ImGui::Checkbox("##UiShowSubtitles", &cfg.show_subtitles);

        ui_kit_.property_row("World markers");
        cfg_changed |= ImGui::Checkbox("##UiShowMarkers", &cfg.show_world_markers);

        ui_kit_.property_row("Marker dialogue");
        cfg_changed |= ImGui::Checkbox("##UiAutoDialogue", &cfg.auto_trigger_marker_dialogue);

        ui_kit_.property_row("Scale mode");
        constexpr std::array<const char*, 4U> kScaleLabels{
            "Fit (Reference 1080p)",
            "Match Height",
            "Match Width",
            "Fixed Pixels",
        };
        const std::size_t mode_idx =
            std::min<std::size_t>(static_cast<std::size_t>(cfg.scale_config.mode), 3U);
        if (ImGui::BeginCombo("##UiScaleMode", kScaleLabels[mode_idx])) {
            for (std::size_t i = 0U; i < kScaleLabels.size(); ++i) {
                if (ImGui::Selectable(kScaleLabels[i], mode_idx == i)) {
                    cfg.scale_config.mode = static_cast<UiScaleMode>(i);
                    cfg_changed = true;
                }
            }
            ImGui::EndCombo();
        }

        ui_kit_.property_row("UI scale");
        cfg_changed |= ImGui::DragFloat(
            "##UiUserScale", &cfg.scale_config.user_scale, 0.02F, 0.50F, 2.50F, "%.2fx");

        ui_kit_.property_row("Safe area %");
        float safe_pct = cfg.scale_config.safe_area_fraction * 100.0F;
        if (ImGui::DragFloat("##UiSafeArea", &safe_pct, 0.25F, 0.0F, 12.0F, "%.1f%%")) {
            cfg.scale_config.safe_area_fraction = safe_pct * 0.01F;
            cfg_changed = true;
        }

        auto edit_cfg_string = [](const char* const id, std::string& str) {
            std::array<char, 128U> buf{};
            const std::size_t n = std::min(str.size(), buf.size() - 1U);
            if (n > 0U) {
                std::memcpy(buf.data(), str.data(), n);
            }
            if (ImGui::InputText(id, buf.data(), buf.size())) {
                str.assign(buf.data());
                return true;
            }
            return false;
        };
        ui_kit_.property_row("Menu title");
        cfg_changed |= edit_cfg_string("##UiTitleText", cfg.title_text);

        ui_kit_.property_row("Menu subtitle");
        cfg_changed |= edit_cfg_string("##UiSubtitleText", cfg.subtitle_text);

        ui_kit_.end_property_grid();
    }
    if (cfg_changed) {
        gameplay_session_->configure_game_ui(cfg);
    }

    ui_kit_.section_header(EditorIcon::refresh, "Localization & Dialogues");
    LocalizationSystem& loc = gameplay_session_->localization();
    const auto locales = loc.available_locales();
    const std::string active_loc(loc.locale());
    std::size_t active_entry_count = 0U;
    if (ImGui::BeginCombo("Active locale", active_loc.c_str())) {
        for (const auto& info : locales) {
            const bool selected = (info.locale == active_loc);
            if (selected) {
                active_entry_count = info.entry_count;
            }
            std::string display = info.locale;
            if (!info.display_name.empty()) {
                display += " (";
                display += info.display_name;
                display += ")";
            }
            if (ImGui::Selectable(display.c_str(), selected)) {
                static_cast<void>(loc.set_locale(info.locale));
                ui_loc_status_ = "Switched locale to " + info.locale + ".";
            }
        }
        ImGui::EndCombo();
    } else {
        for (const auto& info : locales) {
            if (info.locale == active_loc) {
                active_entry_count = info.entry_count;
                break;
            }
        }
    }
    ImGui::Text(
        "Entries in '%s': %zu",
        active_loc.c_str(),
        active_entry_count);

    if (ImGui::Button("Reload localization & dialogues")) {
        loc.reset_to_builtins();
        std::string err;
        const std::filesystem::path loc_dir = asset_root() / "localization";
        const std::size_t loaded_loc =
            std::filesystem::exists(loc_dir) ? loc.load_directory(loc_dir, &err) : 0U;
        if (!active_loc.empty()) {
            static_cast<void>(loc.set_locale(active_loc));
        }
        gameplay_session_->game_ui().clear_dialogues();
        const std::filesystem::path dlg_dir = asset_root() / "dialogues";
        const std::size_t loaded_dlg = std::filesystem::exists(dlg_dir)
            ? gameplay_session_->game_ui().load_dialogue_directory(dlg_dir, &err)
            : 0U;
        ui_loc_status_ = "Loaded " + std::to_string(loaded_loc) +
                         " locale files, " + std::to_string(loaded_dlg) + " dialogue files.";
        if (!err.empty()) {
            ui_loc_status_ += " Note: " + err;
        }
    }

    ui_kit_.section_header(EditorIcon::play, "Play UI Test Actions");
    const bool playing_now = gameplay_session_->active();
    ImGui::BeginDisabled(!playing_now);
    ImGui::InputText("Speaker", ui_test_speaker_buf_.data(), ui_test_speaker_buf_.size());
    ImGui::InputText("Text / Key", ui_test_text_buf_.data(), ui_test_text_buf_.size());
    ImGui::InputText("Dialogue ID", ui_test_dialogue_id_buf_.data(), ui_test_dialogue_id_buf_.size());
    if (ImGui::Button("Push subtitle")) {
        gameplay_session_->game_ui().push_subtitle(
            ui_test_speaker_buf_.data(), ui_test_text_buf_.data(), 4.0F);
    }
    ImGui::SameLine();
    if (ImGui::Button("Show toast")) {
        gameplay_session_->game_ui().show_toast(ui_test_text_buf_.data(), 3.0F);
    }
    ImGui::SameLine();
    if (ImGui::Button("Start dialogue")) {
        if (ui_test_dialogue_id_buf_[0] != '\0') {
            static_cast<void>(gameplay_session_->game_ui().start_dialogue(
                ui_test_dialogue_id_buf_.data()));
        } else {
            static_cast<void>(gameplay_session_->game_ui().start_inline_dialogue(
                ui_test_speaker_buf_.data(), ui_test_text_buf_.data()));
        }
    }
    if (ImGui::Button("Screen: In-Game")) {
        gameplay_session_->game_ui().open_screen(GameUiScreen::in_game);
    }
    ImGui::SameLine();
    if (ImGui::Button("Screen: Pause")) {
        gameplay_session_->game_ui().open_screen(GameUiScreen::pause_menu);
    }
    ImGui::SameLine();
    if (ImGui::Button("Screen: Settings")) {
        gameplay_session_->game_ui().open_screen(GameUiScreen::settings);
    }
    ImGui::SameLine();
    if (ImGui::Button("Screen: Main Menu")) {
        gameplay_session_->game_ui().open_screen(GameUiScreen::main_menu);
    }
    ImGui::EndDisabled();

    if (!ui_loc_status_.empty()) {
        ui_kit_.status_text(ui_loc_status_.c_str(), EditorTone::neutral);
    }
    ImGui::End();
}

namespace {

[[nodiscard]] std::vector<SequencerKeyframe>& camera_cut_sub_curve(
    CameraCutClip& clip,
    const SequencerEditorUiState::CameraSubCurve sub) noexcept {
    switch (sub) {
    case SequencerEditorUiState::CameraSubCurve::fov: return clip.fov_keys;
    case SequencerEditorUiState::CameraSubCurve::roll: return clip.roll_keys;
    case SequencerEditorUiState::CameraSubCurve::exposure: return clip.exposure_keys;
    case SequencerEditorUiState::CameraSubCurve::focus_distance:
        return clip.focus_distance_keys;
    case SequencerEditorUiState::CameraSubCurve::rail_u: return clip.rail_u_keys;
    }
    return clip.fov_keys;
}

[[nodiscard]] const char* camera_sub_curve_label(
    const SequencerEditorUiState::CameraSubCurve sub) noexcept {
    switch (sub) {
    case SequencerEditorUiState::CameraSubCurve::fov: return "FOV (deg)";
    case SequencerEditorUiState::CameraSubCurve::roll: return "Roll (deg)";
    case SequencerEditorUiState::CameraSubCurve::exposure: return "Exposure (EV)";
    case SequencerEditorUiState::CameraSubCurve::focus_distance:
        return "Focus Dist (m)";
    case SequencerEditorUiState::CameraSubCurve::rail_u: return "Rail U (0..1)";
    }
    return "FOV (deg)";
}

[[nodiscard]] std::vector<SequencerKeyframe>* resolve_active_curve(
    SequencerEditorUiState& st,
    float& out_default_value) noexcept {
    out_default_value = 0.0F;
    if (st.selection_kind == SequencerEditorUiState::SelectionKind::property_track &&
        st.selected_track_index < st.sequence.property_tracks.size()) {
        return &st.sequence.property_tracks[st.selected_track_index].keys;
    }
    if (st.selection_kind == SequencerEditorUiState::SelectionKind::camera_cut &&
        st.selected_track_index < st.sequence.camera_cuts.size()) {
        CameraCutClip& clip = st.sequence.camera_cuts[st.selected_track_index];
        switch (st.camera_sub_curve) {
        case SequencerEditorUiState::CameraSubCurve::fov:
            out_default_value = clip.default_fov_degrees;
            break;
        case SequencerEditorUiState::CameraSubCurve::exposure:
            out_default_value = clip.default_exposure_ev;
            break;
        case SequencerEditorUiState::CameraSubCurve::focus_distance:
            out_default_value = clip.default_focus_distance;
            break;
        case SequencerEditorUiState::CameraSubCurve::roll:
            out_default_value = 0.0F;
            break;
        case SequencerEditorUiState::CameraSubCurve::rail_u:
            out_default_value = clip.rail_start_u;
            break;
        }
        return &camera_cut_sub_curve(clip, st.camera_sub_curve);
    }
    return nullptr;
}

void scan_cutscene_files(
    const std::filesystem::path& asset_root,
    std::vector<std::string>& out_files) {
    out_files.clear();
    if (asset_root.empty()) {
        return;
    }
    std::error_code ec;
    if (!std::filesystem::is_directory(asset_root, ec) || ec) {
        return;
    }
    for (const auto& entry :
         std::filesystem::recursive_directory_iterator(
             asset_root,
             std::filesystem::directory_options::skip_permission_denied,
             ec)) {
        if (ec) {
            break;
        }
        std::error_code file_ec;
        if (!entry.is_regular_file(file_ec) || file_ec) {
            continue;
        }
        std::error_code rel_ec;
        const std::filesystem::path rel =
            std::filesystem::relative(entry.path(), asset_root, rel_ec);
        if (rel_ec) {
            continue;
        }
        const std::string rel_utf8 = rel.generic_string();
        if (!rel_utf8.empty() && rel_utf8.ends_with(".naneseq.json")) {
            out_files.push_back(rel_utf8);
        }
    }
    std::sort(out_files.begin(), out_files.end());
}

} // namespace

bool EditorUi::sequencer_preview_active() const noexcept {
    return sequencer_ui_ != nullptr && sequencer_ui_->preview_active;
}

bool EditorUi::sequencer_locks_edit_camera() const noexcept {
    return sequencer_ui_ != nullptr &&
        sequencer_ui_->preview_active &&
        workspace_.lock_camera;
}

SequencerStatusSnapshot EditorUi::sequencer_status() const {
    SequencerStatusSnapshot snap{};
    if (sequencer_ui_ == nullptr) {
        return snap;
    }
    snap.has_sequence = sequencer_ui_->has_sequence;
    snap.relative_path = sequencer_ui_->relative_path;
    snap.sequence_id = sequencer_ui_->sequence.id;
    snap.title = sequencer_ui_->sequence.title;
    snap.dirty = sequencer_ui_->dirty;
    snap.preview_active = sequencer_ui_->preview_active;
    snap.preview_playing = sequencer_ui_->preview_playing;
    snap.lock_camera = workspace_.lock_camera;
    snap.looping = sequencer_ui_->sequence.looping;
    snap.playhead_seconds = sequencer_ui_->playhead_seconds;
    snap.duration_seconds = sequencer_ui_->sequence.duration_seconds;
    snap.frame_rate = sequencer_ui_->sequence.frame_rate;
    snap.camera_cut_count = sequencer_ui_->sequence.camera_cuts.size();
    snap.camera_shake_count = sequencer_ui_->sequence.camera_shakes.size();
    snap.property_track_count = sequencer_ui_->sequence.property_tracks.size();
    snap.animation_clip_count = sequencer_ui_->sequence.animation_clips.size();
    snap.audio_clip_count = sequencer_ui_->sequence.audio_clips.size();
    snap.subtitle_count = sequencer_ui_->sequence.subtitles.size();
    snap.event_key_count = sequencer_ui_->sequence.event_keys.size();
    return snap;
}

void EditorUi::stop_sequencer_preview(
    SceneDocument& scene,
    Renderer* const renderer,
    FlyCamera* const camera) noexcept {
    if (sequencer_ui_ == nullptr) {
        return;
    }
    if (edit_animator_preview_ != nullptr) {
        for (const SceneNodeId id : sequencer_ui_->previewed_anim_nodes) {
            edit_animator_preview_->clear_preview(id);
            if (renderer != nullptr) {
                renderer->remove_skinned_model_pose(id);
            }
        }
    }
    sequencer_ui_->previewed_anim_nodes.clear();
    if (sequencer_ui_->baseline_scene) {
        scene = std::move(*sequencer_ui_->baseline_scene);
        sequencer_ui_->baseline_scene.reset();
        scene_replaced_ = true;
        hierarchy_revision_ = 0U;
        inspector_edit_snapshot_.reset();
        gizmo_edit_snapshot_.reset();
        if (!scene.valid(selected_node_)) {
            selected_node_ = {};
            name_buffer_node_ = {};
        }
    }
    if (sequencer_ui_->baseline_camera && camera != nullptr) {
        *camera = *sequencer_ui_->baseline_camera;
    }
    sequencer_ui_->baseline_camera.reset();
    if (renderer != nullptr) {
        renderer->set_vertical_fov_degrees(camera_vertical_fov);
        renderer->set_camera_exposure_offset_ev(0.0F);
        renderer->set_camera_focus_state(CameraFocusState{});
        renderer->notify_camera_cut();
    }
    sequencer_ui_->preview_active = false;
    sequencer_ui_->preview_playing = false;
    sequencer_ui_->needs_preview_eval = false;
    sequencer_ui_->last_eval_frame = {};
    sequencer_ui_->eval_scratch.reset_frame_state();
}

void EditorUi::update_sequencer_edit_preview(
    const float delta_seconds,
    SceneDocument& scene,
    Renderer& renderer,
    FlyCamera& camera) {
    if (sequencer_ui_ == nullptr ||
        play_state_ != EditorPlayState::edit ||
        !sequencer_ui_->preview_active) {
        return;
    }
    if (!sequencer_ui_->baseline_scene) {
        sequencer_ui_->baseline_scene = scene;
        sequencer_ui_->baseline_camera = camera;
        sequencer_ui_->needs_preview_eval = true;
    }
    const float duration =
        std::max(sequencer_ui_->sequence.duration_seconds, 0.05F);
    if (sequencer_ui_->preview_playing && !sequencer_ui_->dragging_playhead) {
        sequencer_ui_->playhead_seconds += std::max(delta_seconds, 0.0F);
        if (sequencer_ui_->playhead_seconds >= duration) {
            if (sequencer_ui_->sequence.looping) {
                sequencer_ui_->playhead_seconds =
                    std::fmod(sequencer_ui_->playhead_seconds, duration);
            } else {
                sequencer_ui_->playhead_seconds = duration;
                sequencer_ui_->preview_playing = false;
            }
        }
        sequencer_ui_->needs_preview_eval = true;
    }
    sequencer_ui_->playhead_seconds =
        std::clamp(sequencer_ui_->playhead_seconds, 0.0F, duration);
    if (!sequencer_ui_->needs_preview_eval) {
        return;
    }

    if (edit_animator_preview_ != nullptr) {
        for (const SceneNodeId prev_id : sequencer_ui_->previewed_anim_nodes) {
            edit_animator_preview_->clear_preview(prev_id);
            renderer.remove_skinned_model_pose(prev_id);
        }
    }
    sequencer_ui_->previewed_anim_nodes.clear();

    scene = *sequencer_ui_->baseline_scene;
    sequencer_ui_->last_eval_frame = evaluate_cutscene_at_time(
        sequencer_ui_->sequence,
        *sequencer_ui_->baseline_scene,
        sequencer_ui_->playhead_seconds,
        sequencer_ui_->eval_scratch);

    bool any_scene_mutation = false;
    for (const CutsceneEvaluatedNodePose& pose :
         sequencer_ui_->eval_scratch.nodes) {
        SceneNodeId id = pose.node_id;
        if (!scene.valid(id) && pose.node_uuid) {
            id = scene.find_by_uuid(pose.node_uuid);
        }
        if (!scene.valid(id)) {
            continue;
        }
        if (auto node_ref = scene.node(id)) {
            SceneNode& n = node_ref->get();
            if (pose.transform_modified) {
                n.transform = pose.transform;
                any_scene_mutation = true;
            }
            if (pose.visibility_modified) {
                n.visible = pose.visible;
                any_scene_mutation = true;
            }
            if (pose.light_modified) {
                n.light = pose.light;
                any_scene_mutation = true;
            }
            if (pose.material_modified) {
                n.material = pose.material;
                any_scene_mutation = true;
            }
        }
        if (pose.animator_modified) {
            static_cast<void>(scene.set_animator(id, pose.animator));
            any_scene_mutation = true;
        }
        if (edit_animator_preview_ != nullptr &&
            pose.has_anim_clip &&
            !pose.active_anim_clip_name.empty()) {
            edit_animator_preview_->set_preview(
                id,
                pose.active_anim_clip_name,
                false,
                pose.anim_eval_time,
                pose.animator.looping);
            sequencer_ui_->previewed_anim_nodes.push_back(id);
        }
    }
    if (any_scene_mutation) {
        scene.mark_content_changed();
    }

    if (sequencer_ui_->last_eval_frame.has_camera &&
        workspace_.lock_camera) {
        pose_to_fly_camera(sequencer_ui_->last_eval_frame.camera_pose, camera);
        renderer.set_vertical_fov_degrees(
            sequencer_ui_->last_eval_frame.camera_pose.vertical_fov_degrees);
        renderer.set_camera_exposure_offset_ev(
            sequencer_ui_->last_eval_frame.camera_pose.exposure_offset_ev);
        renderer.set_camera_focus_state(
            sequencer_ui_->last_eval_frame.camera_pose.focus);
        if (sequencer_ui_->last_eval_frame.camera_cut_discontinuity) {
            renderer.notify_camera_cut();
        }
    } else if (!workspace_.lock_camera) {
        renderer.set_vertical_fov_degrees(camera_vertical_fov);
        renderer.set_camera_exposure_offset_ev(0.0F);
        renderer.set_camera_focus_state(CameraFocusState{});
    }
    sequencer_ui_->needs_preview_eval = false;
}

void EditorUi::open_cutscene_in_sequencer(
    SceneDocument& scene,
    const std::string_view relative_path) {
    if (sequencer_ui_ == nullptr) {
        return;
    }
    workspace_.panels.sequencer = true;
    std::string err;
    if (!mcp_sequencer_open(scene, relative_path, err)) {
        sequencer_ui_->error = std::move(err);
    }
}

bool EditorUi::mcp_sequencer_new(
    SceneDocument& scene,
    const std::string_view id,
    const std::string_view title,
    const float duration_seconds,
    const float frame_rate,
    const bool looping,
    std::string& error) {
    error.clear();
    if (sequencer_ui_ == nullptr) {
        error = "Sequencer UI state is unavailable.";
        return false;
    }
    if (!std::isfinite(duration_seconds) || duration_seconds < 0.25F ||
        duration_seconds > 3600.0F) {
        error = "Cutscene duration_seconds must be within [0.25, 3600.0].";
        return false;
    }
    if (!std::isfinite(frame_rate) || frame_rate < 1.0F || frame_rate > 240.0F) {
        error = "Cutscene frame_rate must be within [1.0, 240.0].";
        return false;
    }
    stop_sequencer_preview(scene);
    workspace_.panels.sequencer = true;
    sequencer_ui_->reset_to_default(
        id, title, duration_seconds, frame_rate, looping);
    sequencer_ui_->dirty = true;
    sequencer_ui_->status =
        "Created new sequence '" + sequencer_ui_->sequence.id + "'.";
    sequencer_ui_->error.clear();
    return true;
}

bool EditorUi::mcp_sequencer_open(
    SceneDocument& scene,
    const std::string_view relative_path,
    std::string& error) {
    error.clear();
    if (sequencer_ui_ == nullptr) {
        error = "Sequencer UI state is unavailable.";
        return false;
    }
    CutsceneSequence loaded{};
    if (!load_cutscene_sequence_file(
            asset_browser_.root(), relative_path, loaded, error)) {
        return false;
    }
    stop_sequencer_preview(scene);
    workspace_.panels.sequencer = true;
    sequencer_ui_->sequence = std::move(loaded);
    sequencer_ui_->relative_path = std::string(relative_path);
    sequencer_ui_->has_sequence = true;
    sequencer_ui_->dirty = false;
    sequencer_ui_->playhead_seconds = 0.0F;
    sequencer_ui_->timeline_scroll_seconds = 0.0F;
    sequencer_ui_->selection_kind = SequencerEditorUiState::SelectionKind::none;
    sequencer_ui_->selected_track_index = 0U;
    sequencer_ui_->selected_key_index = 0U;
    sequencer_ui_->eval_scratch.reset_frame_state();
    sequencer_ui_->last_eval_frame = {};
    sequencer_ui_->sync_buffers();
    sequencer_ui_->status = "Opened " + sequencer_ui_->relative_path;
    sequencer_ui_->error.clear();
    return true;
}

bool EditorUi::mcp_sequencer_save(
    const std::string_view custom_relative_path,
    std::string& out_saved_path,
    std::string& error) {
    error.clear();
    out_saved_path.clear();
    if (sequencer_ui_ == nullptr || !sequencer_ui_->has_sequence) {
        error = "No cutscene sequence is loaded in Sequencer.";
        return false;
    }
    std::string target = custom_relative_path.empty()
        ? sequencer_ui_->relative_path
        : std::string(custom_relative_path);
    if (target.empty()) {
        target = make_default_cutscene_relative_path(sequencer_ui_->sequence.id);
    }
    sequencer_ui_->sequence =
        sanitize_cutscene_sequence(std::move(sequencer_ui_->sequence));
    if (!save_cutscene_sequence_file(
            sequencer_ui_->sequence,
            asset_browser_.root(),
            target,
            error)) {
        return false;
    }
    sequencer_ui_->relative_path = target;
    sequencer_ui_->dirty = false;
    sequencer_ui_->sync_buffers();
    sequencer_ui_->files_scanned = false;
    refresh_asset_browser();
    out_saved_path = std::move(target);
    sequencer_ui_->status = "Saved " + out_saved_path;
    sequencer_ui_->error.clear();
    return true;
}

bool EditorUi::mcp_sequencer_set_playback(
    SceneDocument& scene,
    Renderer& renderer,
    FlyCamera& camera,
    const bool active,
    const bool playing,
    const std::optional<float> scrub_time_seconds,
    const std::optional<bool> lock_camera,
    std::string& error) {
    error.clear();
    if (sequencer_ui_ == nullptr || !sequencer_ui_->has_sequence) {
        error = "No cutscene sequence is loaded in Sequencer.";
        return false;
    }
    if (play_state_ != EditorPlayState::edit) {
        error = "Sequencer preview control is only available in Edit mode.";
        return false;
    }
    if (!active) {
        stop_sequencer_preview(scene, &renderer, &camera);
        if (scrub_time_seconds) {
            if (!std::isfinite(*scrub_time_seconds)) {
                error = "scrub_time_seconds must be finite.";
                return false;
            }
            sequencer_ui_->playhead_seconds = std::clamp(
                *scrub_time_seconds,
                0.0F,
                std::max(sequencer_ui_->sequence.duration_seconds, 0.05F));
        }
        sequencer_ui_->status = "Sequencer preview stopped.";
        sequencer_ui_->error.clear();
        return true;
    }
    if (scrub_time_seconds && !std::isfinite(*scrub_time_seconds)) {
        error = "scrub_time_seconds must be finite.";
        return false;
    }
    if (!sequencer_ui_->preview_active) {
        sequencer_ui_->baseline_scene = scene;
        sequencer_ui_->baseline_camera = camera;
        sequencer_ui_->preview_active = true;
    }
    sequencer_ui_->preview_playing = playing;
    if (lock_camera) {
        const bool was_locked = workspace_.lock_camera;
        workspace_.lock_camera = *lock_camera;
        if (was_locked && !*lock_camera) {
            if (sequencer_ui_->baseline_camera) {
                camera = *sequencer_ui_->baseline_camera;
            }
            renderer.set_vertical_fov_degrees(camera_vertical_fov);
            renderer.set_camera_exposure_offset_ev(0.0F);
            renderer.set_camera_focus_state(CameraFocusState{});
        }
    }
    if (scrub_time_seconds) {
        sequencer_ui_->playhead_seconds = std::clamp(
            *scrub_time_seconds,
            0.0F,
            std::max(sequencer_ui_->sequence.duration_seconds, 0.05F));
        sequencer_ui_->eval_scratch.reset_frame_state();
    }
    sequencer_ui_->needs_preview_eval = true;
    update_sequencer_edit_preview(0.0F, scene, renderer, camera);
    sequencer_ui_->status = playing
        ? "Sequencer preview playing."
        : "Sequencer preview active.";
    sequencer_ui_->error.clear();
    return true;
}

void EditorUi::set_weather_preview(bool enabled, Renderer& renderer) {
    weather_preview_ = enabled;
    if (play_state_ == EditorPlayState::edit)
        renderer.set_weather_paused(!enabled);
}

bool EditorUi::weather_panel_visible() const noexcept {
    return renderer_ && workspace_.weather_panel_visible(renderer_->weather().available());
}

void EditorUi::build_weather_panel(SceneDocument& scene, Renderer& renderer, FlyCamera& camera) {
    // A saved dock or panel preference must never resurrect an unloaded tool.
    if (!weather_panel_visible()) return;
    ImGui::SetNextWindowSize(ImVec2(410, 720), ImGuiCond_FirstUseEver);
    if (editor_panels::begin("Weather", &workspace_.panels.weather, panel_flags())) {
        auto lighting = renderer.lighting_settings();
        auto field = scene.snow_surface;
        auto cover = scene.snow_cover;
        bool field_changed = false;
        auto weather = scene.weather;
        auto& c = weather.clouds;
        bool clock_changed = false;
        bool preview = weather_preview_;
        ImGui::BeginDisabled(play_state_ != EditorPlayState::edit);
        if (ImGui::Checkbox("Preview weather in Edit", &preview)) {
            workspace_.weather_preview = preview;
            set_weather_preview(preview, renderer);
        }
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Animate water and weather and audition their sounds.");
        ImGui::EndDisabled();
        bool changed = false;
        const auto ocean_node = scene.node(scene.weather_ocean());
        OceanSettings ocean = ocean_node ? ocean_node->get().ocean : OceanSettings{};
        bool ocean_changed = false;
        bool ocean_enabled = ocean_node && ocean_node->get().visible;
        float ocean_level = ocean_node ? ocean_node->get().transform.translation.y : -2.0F;
        if (workspace_section("Ocean", workspace_.ocean)) {
            if (ocean_node) {
                ImGui::TextUnformatted(ocean_node->get().name.c_str());
                ocean_changed |= ImGui::Checkbox("Ocean visible", &ocean_enabled);
                ocean_changed |= ImGui::DragFloat("Sea level (local Y)", &ocean_level, 0.1F, -100000, 100000, "%.2f m", ImGuiSliderFlags_AlwaysClamp);
                if (ocean_enabled && !scene.visible_ocean()) ImGui::TextDisabled("Check parent visibility in the hierarchy.");
                if (ImGui::Button("Calm")) { weather.sea_state = 0; changed = true; }
                ImGui::SameLine();
                if (ImGui::Button("Swell")) { weather.sea_state = default_sea_state; changed = true; }
                ImGui::SameLine();
                if (ImGui::Button("Storm seas")) { weather.sea_state = 1; changed = true; }
                changed |= ImGui::SliderFloat("Sea state", &weather.sea_state, 0, 1, "%.2f", ImGuiSliderFlags_AlwaysClamp);
                ImGui::SetItemTooltip("Scale the authored swell continuously from glassy water to storm waves.");
                ocean_changed |= edit_water_surface(ocean, WaterKind::ocean, renderer.weather().sea_state());
            } else if (play_state_ == EditorPlayState::edit && ImGui::Button("Add ocean")) {
                stop_sequencer_preview(scene, &renderer, &camera);
                checkpoint_scene(scene);
                selected_node_ = scene.create_node("Ocean", SceneNodeKind::ocean);
                if (auto node = scene.node(selected_node_)) node->get().transform.translation.y = -2.0F;
            }
        }
        ImGui::SeparatorText("Time of day");
        float hour = static_cast<float>(lighting.hour);
        float day = static_cast<float>(lighting.day_seconds);
        if (ImGui::SliderFloat("Hour", &hour, 0, 23.999F, "%.2f h", ImGuiSliderFlags_AlwaysClamp)) {
            lighting.hour = hour;
            clock_changed = true;
        }
        const auto& channels = renderer.weather().channels();
        clock_changed |= ImGui::Checkbox("Advance time", &lighting.cycle);
        if (ImGui::DragFloat("Day length", &day, 1, 1, 864000, "%.0f s", ImGuiSliderFlags_AlwaysClamp)) {
            lighting.day_seconds = day;
            clock_changed = true;
        }
        changed |= ImGui::Checkbox("Starlight", &weather.starlight);
        ImGui::SetItemTooltip("Let stars and the Milky Way light surfaces and fog. The stars stay visible when off.");
        constexpr auto clamp = ImGuiSliderFlags_AlwaysClamp;
        const auto star_slider = [&](const char* label, std::uint8_t& level) {
            int percent = level;
            if (ImGui::SliderInt(label, &percent, 0, 100, "%d%%", clamp)) {
                level = static_cast<std::uint8_t>(percent);
                changed = true;
            }
        };
        ImGui::BeginDisabled(!weather.starlight);
        star_slider("Starlight intensity", weather.stars.fill);
        ImGui::SetItemTooltip("Stellar light on surfaces and fog. Leaves the visible sky and moon unchanged.");
        ImGui::EndDisabled();
        star_slider("Star brightness", weather.stars.brightness);
        ImGui::SetItemTooltip("Brightness of individual stars in the sky.");
        star_slider("Milky Way", weather.stars.milky_way);
        ImGui::SetItemTooltip("Brightness of the galactic band. Set to zero for a city sky.");
        ImGui::SeparatorText("Moon");
        auto& moon = weather.moon;
        changed |= ImGui::Checkbox("Show moon", &moon.enabled);
        if (moon.enabled) {
            const auto& live = renderer.weather().moon();
            const auto position = observe_moon(live, lighting, renderer.solar_orbit());
            const bool below = position.elevation <= -0.5F * live.diameter_degrees;
            ImGui::SameLine();
            ImGui::BeginDisabled(play_state_ != EditorPlayState::edit || !live.enabled || below ||
                                 live.phase == 0 || live.phase == 1 || live.intensity == 0);
            if (ImGui::Button("Look at moon"))
                camera = FlyCamera(camera.position(), glm::radians(position.azimuth), glm::radians(position.elevation));
            ImGui::EndDisabled();
            ImGui::SetItemTooltip("Turn the edit camera toward the moon.");
            changed |= ImGui::SliderFloat("Phase", &moon.phase, 0, 1, "%.3f", clamp);
            ImGui::SetItemTooltip("Phase sets the angle from the sun. It stays fixed as time advances.");
            if (ImGui::Button("New")) { moon.phase = 0; changed = true; }
            ImGui::SameLine();
            if (ImGui::Button("First quarter")) { moon.phase = 0.25F; changed = true; }
            ImGui::SameLine();
            if (ImGui::Button("Full")) { moon.phase = 0.5F; changed = true; }
            ImGui::SameLine();
            if (ImGui::Button("Last quarter")) { moon.phase = 0.75F; changed = true; }
            changed |= ImGui::SliderFloat("Diameter", &moon.diameter_degrees, 0.1F, 45, "%.2f deg", clamp);
            changed |= ImGui::SliderFloat("Intensity", &moon.intensity, 0, 16, "%.2f", clamp);
            ImGui::SetItemTooltip("Reflected brightness of the disc and its light on the scene at night.");
            changed |= ImGui::ColorEdit3("Moon color", moon.color.data());
            ImGui::TextDisabled("Azimuth %.1f deg   Elevation %+.1f deg", position.azimuth, position.elevation);
            ImGui::SetItemTooltip("Position follows the sun. 0 degrees faces +X, 90 faces +Z.");
            if (live.phase == 0 || live.phase == 1) ImGui::TextDisabled("New moon");
            else if (below) ImGui::TextDisabled("Below the horizon");
            else ImGui::TextDisabled("%.0f%% illuminated", 100.0F * position.illuminated_fraction);
        }
        ImGui::BeginDisabled(!renderer.fog_supported());
        if (channels.clouds || channels.rain || channels.snow) {
            ImGui::SeparatorText("Wind");
            changed |= ImGui::SliderFloat("Wind heading", &c.wind_direction, 0, 360, "%.0f deg", clamp);
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("0 degrees moves toward +X, 90 toward +Z.");
            changed |= ImGui::DragFloat("Wind speed", &c.wind_speed, 0.25F, 0, 200, "%.1f m/s", clamp);
        }
        if (channels.clouds) {
            ImGui::SeparatorText("Volumetric clouds");
            changed |= ImGui::Checkbox("Enable cloud layer", &c.enabled);
            bool fair_preset = false;
            if (ImGui::Button("Clear")) { c.coverage = 0; fair_preset = true; }
            ImGui::SameLine();
            if (ImGui::Button("Scattered")) { c.coverage = 0.48F; c.density = 0.85F; fair_preset = true; }
            ImGui::SameLine();
            if (ImGui::Button("Overcast")) { c.coverage = 1; c.density = 2; c.shadow_strength = 1; fair_preset = true; }
            if (fair_preset) {
                weather.sea_state = default_sea_state;
                c.enabled = true;
                if (renderer.thunderstorm().available()) {
                    weather.storm.enabled = false;
                    renderer.thunderstorm().set_override(std::nullopt);
                }
                weather.storm.rain_buildup = 0;
                if (channels.rain) weather.rain.enabled = false;
                if (channels.snow) weather.snow.enabled = false;
                changed = true;
            }
            changed |= ImGui::SliderFloat("Coverage", &c.coverage, 0, 1, "%.2f", clamp);
            changed |= ImGui::SliderFloat("Density", &c.density, 0, 4, "%.2f", clamp);
            changed |= ImGui::SliderFloat("Initial cloud gradient", &c.gradient_strength, 0, 1, "%.2f", clamp);
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("At 1, the sky clears on one side of a front carried by the wind.");
            if (c.gradient_strength > 0) {
                changed |= ImGui::SliderFloat("Gradient heading", &c.gradient_heading, 0, 360, "%.0f deg", clamp);
                changed |= ImGui::DragFloat("Start offset", &c.gradient_offset, 10, -1000000, 1000000, "%.0f m", clamp);
                changed |= ImGui::DragFloat("Gradient width", &c.gradient_width, 5, 1, 100000, "%.0f m", clamp);
                float blend = c.gradient_blend * 100.0F;
                if (ImGui::SliderFloat("Edge blending", &blend, 0, 100, "%.0f%%", clamp)) {
                    c.gradient_blend = blend * 0.01F;
                    changed = true;
                }
                if (ImGui::IsItemHovered()) ImGui::SetTooltip("Fade cloud density across the front. Higher values leave more translucent wisps.");
                if (ImGui::Button("Center start at camera")) {
                    const float heading = glm::radians(c.gradient_heading);
                    const auto eye = camera.position();
                    c.gradient_offset = std::clamp(eye.x * std::cos(heading) + eye.z * std::sin(heading),
                        -1000000.0F, 1000000.0F);
                    changed = true;
                }
            }
            float chance = c.variation_chance * 100.0F;
            if (ImGui::SliderFloat("Varied formations", &chance, 0, 100, "%.0f%%", clamp)) {
                c.variation_chance = chance * 0.01F;
                changed = true;
            }
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("Share of cloud formations with individual variations.");
            float amount = c.variation_amount * 100.0F;
            if (ImGui::SliderFloat("Variation range", &amount, 0, 100, "+/- %.0f%%", clamp)) {
                c.variation_amount = amount * 0.01F;
                changed = true;
            }
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("Varies width, thickness, height and density around their base values.");
            changed |= ImGui::DragFloat("Base altitude", &c.base_height, 2, -10000, 20000, "%.0f m", clamp);
            changed |= ImGui::DragFloat("Layer thickness", &c.thickness, 2, 10, 10000, "%.0f m", clamp);
            changed |= ImGui::SliderFloat("Shadow strength", &c.shadow_strength, 0, 1, "%.2f", clamp);
            ImGui::SeparatorText("Cloud front");
            auto& storm = weather.storm;
            if (ImGui::Button("Rain front")) {
                c.enabled = true; c.coverage = 0.70F; c.density = 1.1F; storm.rain_buildup = 0.90F;
                if (renderer.thunderstorm().available()) {
                    storm.enabled = false;
                    renderer.thunderstorm().set_override(std::nullopt);
                }
                changed = true;
            }
            changed |= ImGui::SliderFloat("Rain buildup", &storm.rain_buildup, 0, 1, "%.2f", clamp);
            if (renderer.thunderstorm().available()) {
                ImGui::SeparatorText("Lightning and thunder");
                if (ImGui::Button("Thunderstorm")) {
                    weather.sea_state = 1.0F;
                    c.enabled = true; c.coverage = 0.82F; c.density = 1.3F; storm.rain_buildup = 1.0F;
                    storm.enabled = true; renderer.thunderstorm().set_override(std::nullopt); changed = true;
                }
                if (ImGui::Checkbox("Storm enabled in scene", &storm.enabled)) {
                    if (storm.enabled) weather.sea_state = 1.0F;
                    renderer.thunderstorm().set_override(std::nullopt); changed = true;
                }
                changed |= ImGui::DragFloat("Discharge interval", &storm.interval_seconds, 0.2F, 2, 120, "%.1f s", clamp);
                changed |= ImGui::SliderFloat("Cloud flash strength", &storm.flash_strength, 0, 1, "%.2f", clamp);
                changed |= ImGui::SliderFloat("Thunder volume", &storm.thunder_volume, 0, 1, "%.2f", clamp);
                changed |= ImGui::DragFloat("Thunder duration", &storm.thunder_duration, 0.1F, 0.5F, 15, "%.1f s", clamp);
                ImGui::BeginDisabled(!c.enabled || c.coverage <= 0 || c.density <= 0 || renderer.thunderstorm().running());
                if (ImGui::Button("Start simulation")) {
                    if (play_state_ == EditorPlayState::edit) set_weather_preview(true, renderer);
                    renderer.thunderstorm().set_override(true);
                }
                ImGui::EndDisabled();
                ImGui::SameLine();
                if (ImGui::Button("Stop simulation")) renderer.thunderstorm().set_override(false);
                ImGui::SameLine();
                ImGui::TextDisabled("%s", renderer.thunderstorm().running() ? "Running" : "Stopped");
            }
        }
        if (channels.rain) {
            ImGui::SeparatorText("Rain");
            auto& rain = weather.rain;
            changed |= ImGui::Checkbox("Rain enabled", &rain.enabled);
            if (ImGui::Button("Drizzle")) { rain.enabled = true; rain.intensity = .18F; changed = true; }
            ImGui::SameLine();
            if (ImGui::Button("Downpour")) { rain.enabled = true; rain.intensity = 1; changed = true; }
            changed |= ImGui::SliderFloat("Rain intensity", &rain.intensity, 0, 1, "%.2f", clamp);
            changed |= ImGui::DragFloat("Drop speed", &rain.fall_speed, .1F, 1, 20, "%.1f m/s", clamp);
            changed |= ImGui::SliderFloat("Surface splashes", &rain.splashes, 0, 1, "%.2f", clamp);
            changed |= ImGui::SliderFloat("Rain volume", &rain.volume, 0, 1, "%.2f", clamp);
        }
        if (channels.snow) {
            ImGui::SeparatorText("Snow");
            auto& snow = weather.snow;
            changed |= ImGui::Checkbox("Snowfall enabled", &snow.enabled);
            const auto preset = [&](float intensity, float blowing) {
                snow.enabled = true;
                snow.intensity = intensity;
                snow.blizzard = blowing;
                changed = true;
            };
            if (ImGui::Button("Flurries")) preset(.3F, 0.F);
            ImGui::SameLine();
            if (ImGui::Button("Blizzard")) preset(1.F, 1.F);
            changed |= ImGui::SliderFloat("Snowfall intensity", &snow.intensity, 0, 1, "%.2f", clamp);
            changed |= ImGui::SliderFloat("Blowing snow", &snow.blizzard, 0, 1, "%.2f", clamp);
            int fall_speed = weather.rain.snow_fall_speed_percent;
            if (ImGui::SliderInt("Fall speed", &fall_speed, 0, max_snow_fall_speed_percent, "%d%%", clamp)) {
                weather.rain.snow_fall_speed_percent = static_cast<std::uint8_t>(fall_speed);
                changed = true;
            }
            ImGui::SetItemTooltip("%s", snow_speed_hint);
            for (const auto& flake : snow_flake_fields) {
                int value = snow.*flake.member;
                if (ImGui::SliderInt(flake.label, &value, flake.minimum, flake.maximum, "%d%%", clamp)) {
                    snow.*flake.member = static_cast<std::uint8_t>(value);
                    changed = true;
                }
                ImGui::SetItemTooltip("%s", flake.description);
            }
            if (ImGui::Button("Reset flakes")) {
                weather.rain.snow_fall_speed_percent = 100;
                for (const auto& flake : snow_flake_fields) snow.*flake.member = SnowSettings{}.*flake.member;
                changed = true;
            }
        }
        ImGui::EndDisabled();
        ImGui::Separator();
        if (channels.snow && project_snow_enabled &&
            ImGui::CollapsingHeader("Snow cover", ImGuiTreeNodeFlags_DefaultOpen)) {
            ImGui::PushID("cover");
            if (ImGui::Checkbox("Snow on scene surfaces", &cover.enabled) && cover.enabled && field.enabled) {
                field.enabled = false;
                field_changed = true;
            }
            if (cover.enabled && play_state_ == EditorPlayState::edit && !has_snow_preview)
                ImGui::TextWrapped("This project has no snow preview provider.");
            if (preview_snow_amount)
                ImGui::Text("Open ground   %.0f%%   %.1f cm", *preview_snow_amount * 100.F,
                            cover.depth * *preview_snow_amount * 100.F);
            ImGui::Checkbox("Estimate from previous day", &cover.automatic);
            ImGui::SetItemTooltip("Use the initial cover estimated by the project. Turn off to set the initial cover.");
            for (const auto& f : snow_cover_fields) {
                const bool initial = f.member == &SnowCoverSettings::amount;
                ImGui::BeginDisabled(initial && cover.automatic);
                if (initial || f.member == &SnowCoverSettings::limit) {
                    float percent = cover.*f.member * 100.F;
                    if (ImGui::SliderFloat(f.label, &percent, 0, 100, "%.0f%%", clamp))
                        cover.*f.member = percent / 100.F;
                    ImGui::SetItemTooltip(initial ? "Starting cover, capped by Maximum cover." :
                        "Limit on accumulation, as a percentage of the base depth.");
                } else {
                    ImGui::SliderFloat(f.label, &(cover.*f.member), f.minimum, f.maximum, "%.3f", clamp);
                }
                if (f.member == &SnowCoverSettings::accumulation)
                    ImGui::SetItemTooltip("Fraction of base depth added per game hour at full snowfall. Clear skies add nothing.");
                ImGui::EndDisabled();
            }
            if (!snow_controls.empty()) ImGui::SeparatorText("Project settings");
            for (const auto& control : snow_controls) {
                float value = cover.value(control);
                if (ImGui::SliderFloat(control.label, &value, control.minimum, control.maximum, "%.3f", clamp)
                    && !cover.set(control.key, value)) report_asset_error("Too many project snow settings.");
            }
            if (ImGui::Button("Reset snow settings")) {
                const bool enabled = cover.enabled;
                cover = SnowCoverSettings{};
                cover.enabled = enabled;
            }
            ImGui::PopID();
        }
        if (channels.snow && workspace_section("Separate snow test field", workspace_.snow)) {
            field_changed |= ImGui::Checkbox("Enable test field", &field.enabled);
            if (field.enabled) cover.enabled = false;
            field_changed |= ImGui::DragFloat3("Bed center", field.center.data(), 0.05F, -100000, 100000, "%.2f m", clamp);
            field_changed |= ImGui::DragFloat2("Field size (XZ)", field.size.data(), 0.1F, 2, 32, "%.2f m", clamp);
            field_changed |= ImGui::DragFloat("Powder depth", &field.depth, 0.005F, 0.02F, 1, "%.3f m", clamp);
        }
        changed |= ImGui::DragFloat("Transition", &weather.transition_seconds, 0.1F, 0, 86400, "%.1f s", clamp);
        if ((channels.clouds || channels.rain || channels.snow) && !renderer.fog_supported())
            ImGui::TextWrapped("Clouds and precipitation require sampled scene depth and HDR blending.");
        if (clock_changed && !lighting.dynamic) {
            lighting.dynamic = true;
            clock_changed = true;
        }
        changed |= cover != scene.snow_cover;
        if ((changed || field_changed || ocean_changed || clock_changed) && (!clock_changed || renderer.set_lighting_settings(lighting))) {
            if (play_state_ == EditorPlayState::edit && !weather_editing_) checkpoint_scene(scene);
            if (ocean_changed) {
                auto& node = ocean_node->get();
                node.ocean = ocean;
                node.visible = ocean_enabled;
                node.transform.translation.y = ocean_level;
            }
            if (clock_changed) scene.lighting = lighting;
            if (changed) { scene.weather = weather; scene.snow_cover = cover; }
            if (field_changed) scene.snow_surface = field;
            if (ocean_changed || field_changed || play_state_ == EditorPlayState::edit) scene.mark_content_changed();
            weather_editing_ = true;
        }
    }
    if (!ImGui::IsAnyItemActive()) weather_editing_ = false;
    ImGui::End();
}

void EditorUi::build_sequencer_panel(
    SceneDocument& scene,
    Renderer& renderer,
    FlyCamera& camera) {
    if (sequencer_ui_ != nullptr &&
        !sequencer_ui_->pending_runtime_cutscene.empty() &&
        play_state_ == EditorPlayState::playing &&
        gameplay_session_ != nullptr &&
        gameplay_session_->active()) {
        gameplay_session_->gameplay_world().request_cutscene(
            sequencer_ui_->pending_runtime_cutscene);
        sequencer_ui_->pending_runtime_cutscene.clear();
    }
    if (!workspace_.panels.sequencer || sequencer_ui_ == nullptr) {
        return;
    }
    SequencerEditorUiState& st = *sequencer_ui_;
    if (!st.files_scanned) {
        scan_cutscene_files(asset_browser_.root(), st.available_files);
        st.files_scanned = true;
    }

    ImGui::SetNextWindowSize(
        ImVec2(840.0F, 300.0F), ImGuiCond_FirstUseEver);
    if (!editor_panels::begin("Sequencer", &workspace_.panels.sequencer, panel_flags())) {
        ImGui::End();
        return;
    }

    const bool can_edit = play_state_ == EditorPlayState::edit;
    CutsceneSequence& seq = st.sequence;

    // 1. File / Transport bar
    if (ImGui::SmallButton("New##SeqNew")) {
        stop_sequencer_preview(scene, &renderer, &camera);
        st.reset_to_default();
        st.dirty = true;
        st.status = "Created new sequence.";
        st.error.clear();
    }
    ImGui::SameLine();
    ImGui::SetNextItemWidth(170.0F);
    if (ImGui::BeginCombo(
            "##SeqFilePicker",
            st.relative_path.empty()
                ? "(choose cutscene)"
                : st.relative_path.c_str())) {
        if (ImGui::Selectable("Refresh list...##SeqRefreshList", false)) {
            scan_cutscene_files(asset_browser_.root(), st.available_files);
        }
        ImGui::Separator();
        for (const std::string& rel : st.available_files) {
            const bool is_sel = rel == st.relative_path;
            if (ImGui::Selectable(rel.c_str(), is_sel)) {
                std::string err;
                if (!mcp_sequencer_open(scene, rel, err)) {
                    st.error = std::move(err);
                }
            }
        }
        ImGui::EndCombo();
    }
    ImGui::SameLine();
    ImGui::SetNextItemWidth(210.0F);
    if (ImGui::InputText(
            "##SeqPathInput",
            st.path_buffer.data(),
            st.path_buffer.size())) {
        st.relative_path = st.path_buffer.data();
    }
    ImGui::SameLine();
    if (ImGui::SmallButton("Open##SeqOpenBtn")) {
        std::string err;
        if (!mcp_sequencer_open(scene, st.path_buffer.data(), err)) {
            st.error = std::move(err);
        }
    }
    ImGui::SameLine();
    if (ImGui::SmallButton("Save##SeqSaveBtn")) {
        std::string saved;
        std::string err;
        if (!mcp_sequencer_save(st.path_buffer.data(), saved, err)) {
            st.error = std::move(err);
        }
    }

    ImGui::SameLine(0.0F, 14.0F);
    ImGui::BeginDisabled(!can_edit);
    if (st.preview_playing) {
        if (ImGui::SmallButton("Pause##SeqPause")) {
            st.preview_playing = false;
        }
    } else {
        if (ImGui::SmallButton("Play##SeqPlay")) {
            if (!st.preview_active) {
                st.baseline_scene = scene;
                st.baseline_camera = camera;
                st.preview_active = true;
            }
            if (st.playhead_seconds >= seq.duration_seconds - 1.0e-3F) {
                st.playhead_seconds = 0.0F;
                st.eval_scratch.reset_frame_state();
            }
            st.preview_playing = true;
            st.needs_preview_eval = true;
        }
    }
    ImGui::SameLine();
    if (ImGui::SmallButton("Stop##SeqStop")) {
        stop_sequencer_preview(scene, &renderer, &camera);
        st.playhead_seconds = 0.0F;
    }
    ImGui::EndDisabled();

    ImGui::SameLine();
    if (ImGui::SmallButton("Play Runtime##SeqPlayGame")) {
        std::string saved_rel;
        std::string save_err;
        if (mcp_sequencer_save(st.path_buffer.data(), saved_rel, save_err)) {
            if (play_state_ == EditorPlayState::edit) {
                stop_sequencer_preview(scene, &renderer, &camera);
                st.pending_runtime_cutscene = saved_rel;
                start_play(scene);
            } else if (gameplay_session_ != nullptr &&
                       gameplay_session_->active()) {
                gameplay_session_->gameplay_world().request_cutscene(saved_rel);
            }
        } else {
            st.error = std::move(save_err);
        }
    }

    // Row 2: Scrub, Duration, FPS, Flags
    bool seq_edited = false;
    const float duration = std::max(seq.duration_seconds, 0.25F);
    ImGui::SetNextItemWidth(160.0F);
    if (ImGui::SliderFloat(
            "##SeqPlayhead",
            &st.playhead_seconds,
            0.0F,
            duration,
            "%.2fs",
            ImGuiSliderFlags_AlwaysClamp) &&
        can_edit) {
        if (!st.preview_active) {
            st.baseline_scene = scene;
            st.baseline_camera = camera;
            st.preview_active = true;
        }
        st.preview_playing = false;
        st.needs_preview_eval = true;
    }
    ImGui::SameLine();
    ImGui::SetNextItemWidth(76.0F);
    if (ImGui::DragFloat(
            "Dur##SeqDur",
            &seq.duration_seconds,
            0.1F,
            0.25F,
            3600.0F,
            "%.2fs",
            ImGuiSliderFlags_AlwaysClamp)) {
        st.playhead_seconds =
            std::min(st.playhead_seconds, seq.duration_seconds);
        seq_edited = true;
    }
    ImGui::SameLine();
    ImGui::SetNextItemWidth(62.0F);
    if (ImGui::DragFloat(
            "FPS##SeqFps",
            &seq.frame_rate,
            0.5F,
            1.0F,
            240.0F,
            "%.0f",
            ImGuiSliderFlags_AlwaysClamp)) {
        seq_edited = true;
    }
    ImGui::SameLine();
    if (ImGui::Checkbox("Loop##SeqLoop", &seq.looping)) {
        seq_edited = true;
    }
    ImGui::SameLine();
    if (ImGui::Checkbox("Lock Cam##SeqLockCam", &workspace_.lock_camera) &&
        st.preview_active) {
        if (!workspace_.lock_camera) {
            if (st.baseline_camera) {
                camera = *st.baseline_camera;
            }
            renderer.set_vertical_fov_degrees(camera_vertical_fov);
            renderer.set_camera_exposure_offset_ev(0.0F);
            renderer.set_camera_focus_state(CameraFocusState{});
        } else {
            st.needs_preview_eval = true;
        }
    }
    ImGui::SameLine();
    static_cast<void>(ImGui::Checkbox("Curves##SeqCurves", &workspace_.curves));
    ImGui::SameLine();
    static_cast<void>(ImGui::Checkbox("Settings##SeqSettings", &workspace_.sequencer_settings));
    if (st.dirty) {
        ImGui::SameLine();
        ui_kit_.badge("UNSAVED", EditorTone::warning);
    }

    if (workspace_.sequencer_settings) {
        ImGui::Separator();
        ImGui::SetNextItemWidth(160.0F);
        if (ImGui::InputText("ID##SeqId", st.id_buffer.data(), st.id_buffer.size())) {
            seq.id = st.id_buffer.data();
            seq_edited = true;
        }
        ImGui::SameLine();
        ImGui::SetNextItemWidth(200.0F);
        if (ImGui::InputText(
                "Title##SeqTitle", st.title_buffer.data(), st.title_buffer.size())) {
            seq.title = st.title_buffer.data();
            seq_edited = true;
        }
        ImGui::SameLine();
        seq_edited |= ImGui::Checkbox("Skippable##SeqSkip", &seq.skippable);
        ImGui::SameLine();
        seq_edited |= ImGui::Checkbox("Lock Input##SeqLockIn", &seq.lock_player_input);
        ImGui::SameLine();
        seq_edited |=
            ImGui::Checkbox("Pause Sim##SeqPauseSim", &seq.pause_gameplay_simulation);
        ImGui::SameLine();
        seq_edited |= ImGui::Checkbox("Hide HUD##SeqHideHud", &seq.hide_hud);
        ImGui::SetNextItemWidth(90.0F);
        seq_edited |= ImGui::DragFloat(
            "Letterbox##SeqLb", &seq.letterbox_aspect, 0.05F, 0.0F, 4.0F, "%.2f");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(80.0F);
        seq_edited |= ImGui::DragFloat(
            "Blend In##SeqBI", &seq.blend_in_seconds, 0.05F, 0.0F, 10.0F, "%.2fs");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(80.0F);
        seq_edited |= ImGui::DragFloat(
            "Blend Out##SeqBO", &seq.blend_out_seconds, 0.05F, 0.0F, 10.0F, "%.2fs");
    }

    // Track creation buttons
    ImGui::Separator();
    const SceneUuid selected_uuid =
        scene.valid(selected_node_)
            ? scene.uuid(selected_node_).value_or(SceneUuid{})
            : SceneUuid{};
    if (ImGui::SmallButton("+ Cam Cut") &&
        seq.camera_cuts.size() < maximum_cutscene_clips) {
        CameraCutClip clip{};
        clip.start_time = st.playhead_seconds;
        clip.end_time = std::min(seq.duration_seconds, st.playhead_seconds + 2.5F);
        if (clip.end_time <= clip.start_time + 0.05F) {
            clip.end_time = clip.start_time + 0.5F;
        }
        clip.camera_node_uuid = selected_uuid;
        seq.camera_cuts.push_back(std::move(clip));
        st.selection_kind = SequencerEditorUiState::SelectionKind::camera_cut;
        st.selected_track_index = seq.camera_cuts.size() - 1U;
        seq_edited = true;
    }
    ImGui::SameLine();
    if (ImGui::SmallButton("+ Shake") &&
        seq.camera_shakes.size() < maximum_cutscene_clips) {
        CameraShakeClip shake{};
        shake.start_time = st.playhead_seconds;
        shake.duration = 0.6F;
        seq.camera_shakes.push_back(shake);
        st.selection_kind = SequencerEditorUiState::SelectionKind::camera_shake;
        st.selected_track_index = seq.camera_shakes.size() - 1U;
        seq_edited = true;
    }
    ImGui::SameLine();
    if (ImGui::SmallButton("+ Property") &&
        seq.property_tracks.size() < maximum_cutscene_tracks) {
        SequencerPropertyTrack tr{};
        tr.target_node_uuid = selected_uuid;
        tr.keys.push_back(SequencerKeyframe{.time = 0.0F, .value = 0.0F});
        tr.keys.push_back(SequencerKeyframe{
            .time = std::max(0.5F, seq.duration_seconds), .value = 1.0F});
        seq.property_tracks.push_back(std::move(tr));
        st.selection_kind =
            SequencerEditorUiState::SelectionKind::property_track;
        st.selected_track_index = seq.property_tracks.size() - 1U;
        st.selected_key_index = 0U;
        seq_edited = true;
    }
    ImGui::SameLine();
    if (ImGui::SmallButton("+ Anim") &&
        seq.animation_clips.size() < maximum_cutscene_clips) {
        SequencerAnimationClip ac{};
        ac.target_node_uuid = selected_uuid;
        ac.start_time = st.playhead_seconds;
        ac.end_time = std::min(seq.duration_seconds, st.playhead_seconds + 2.0F);
        if (ac.end_time <= ac.start_time + 0.05F) {
            ac.end_time = ac.start_time + 0.5F;
        }
        seq.animation_clips.push_back(std::move(ac));
        st.selection_kind =
            SequencerEditorUiState::SelectionKind::animation_clip;
        st.selected_track_index = seq.animation_clips.size() - 1U;
        seq_edited = true;
    }
    ImGui::SameLine();
    if (ImGui::SmallButton("+ Audio") &&
        seq.audio_clips.size() < maximum_cutscene_clips) {
        SequencerAudioClip au{};
        au.start_time = st.playhead_seconds;
        au.spatial_node_uuid = selected_uuid;
        seq.audio_clips.push_back(std::move(au));
        st.selection_kind = SequencerEditorUiState::SelectionKind::audio_clip;
        st.selected_track_index = seq.audio_clips.size() - 1U;
        seq_edited = true;
    }
    ImGui::SameLine();
    if (ImGui::SmallButton("+ Subtitle") &&
        seq.subtitles.size() < maximum_cutscene_clips) {
        SequencerSubtitleClip sub{};
        sub.start_time = st.playhead_seconds;
        sub.end_time = std::min(seq.duration_seconds, st.playhead_seconds + 2.5F);
        if (sub.end_time <= sub.start_time + 0.05F) {
            sub.end_time = sub.start_time + 0.5F;
        }
        sub.speaker_key = "Speaker";
        sub.text_key = "Subtitle text";
        seq.subtitles.push_back(std::move(sub));
        st.selection_kind = SequencerEditorUiState::SelectionKind::subtitle;
        st.selected_track_index = seq.subtitles.size() - 1U;
        seq_edited = true;
    }
    ImGui::SameLine();
    if (ImGui::SmallButton("+ Event") &&
        seq.event_keys.size() < maximum_cutscene_clips) {
        SequencerEventKey ev{};
        ev.time = st.playhead_seconds;
        ev.event_name = "event";
        ev.target_node_uuid = selected_uuid;
        seq.event_keys.push_back(std::move(ev));
        st.selection_kind = SequencerEditorUiState::SelectionKind::event_key;
        st.selected_track_index = seq.event_keys.size() - 1U;
        seq_edited = true;
    }
    ImGui::SameLine(0.0F, 14.0F);
    ImGui::SetNextItemWidth(90.0F);
    static_cast<void>(ImGui::SliderFloat(
        "Zoom##SeqZoom",
        &workspace_.timeline_zoom,
        0.25F,
        8.0F,
        "%.2fx",
        ImGuiSliderFlags_AlwaysClamp));

    if (!st.error.empty()) {
        ui_kit_.status_text(st.error.c_str(), EditorTone::danger);
    } else if (!st.status.empty()) {
        ImGui::SameLine();
        ImGui::TextDisabled("%s", st.status.c_str());
    }

    // 2. Main Split: Timeline/Curve on left, Track Inspector on right
    const ImVec2 avail = ImGui::GetContentRegionAvail();
    const float inspector_width = std::clamp(avail.x * 0.34F, 260.0F, 420.0F);
    const float canvas_width = std::max(avail.x - inspector_width - 8.0F, 220.0F);
    const float body_height = std::max(avail.y, 130.0F);

    if (ImGui::BeginChild(
            "##SeqTimelineArea", ImVec2(canvas_width, body_height), true)) {
        const float px_per_sec =
            std::max((canvas_width - 140.0F) / std::max(duration, 0.25F), 16.0F) *
            workspace_.timeline_zoom;
        const float label_col_w = 130.0F;
        const float ruler_h = 22.0F;
        const float row_h = 22.0F;

        const ImVec2 canvas_pos = ImGui::GetCursorScreenPos();
        const float timeline_x0 = canvas_pos.x + label_col_w;
        const float timeline_w = std::max(
            ImGui::GetContentRegionAvail().x - label_col_w, 60.0F);
        const auto time_to_x = [&](const float t) noexcept {
            return timeline_x0 +
                (t - st.timeline_scroll_seconds) * px_per_sec;
        };
        const auto x_to_time = [&](const float x) noexcept {
            return std::clamp(
                st.timeline_scroll_seconds + (x - timeline_x0) / px_per_sec,
                0.0F,
                duration);
        };

        // Ruler interaction
        ImGui::SetCursorScreenPos(ImVec2(timeline_x0, canvas_pos.y));
        static_cast<void>(ImGui::InvisibleButton(
            "##SeqRulerHit", ImVec2(timeline_w, ruler_h)));
        if (ImGui::IsItemActive() &&
            ImGui::IsMouseDown(ImGuiMouseButton_Left) &&
            can_edit) {
            st.dragging_playhead = true;
            st.playhead_seconds = x_to_time(ImGui::GetIO().MousePos.x);
            if (!st.preview_active) {
                st.baseline_scene = scene;
                st.baseline_camera = camera;
                st.preview_active = true;
            }
            st.preview_playing = false;
            st.needs_preview_eval = true;
        } else if (st.dragging_playhead &&
                   !ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
            st.dragging_playhead = false;
        }

        ImDrawList* const dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled(
            canvas_pos,
            ImVec2(canvas_pos.x + label_col_w + timeline_w, canvas_pos.y + ruler_h),
            IM_COL32(34, 38, 46, 255));
        dl->PushClipRect(
            ImVec2(timeline_x0, canvas_pos.y),
            ImVec2(timeline_x0 + timeline_w, canvas_pos.y + body_height),
            true);
        const float step_sec = workspace_.timeline_zoom >= 3.0F
            ? 0.25F
            : (workspace_.timeline_zoom >= 1.5F ? 0.5F : 1.0F);
        for (float t = 0.0F; t <= duration + 1.0e-4F; t += step_sec) {
            const float tx = time_to_x(t);
            if (tx < timeline_x0 - 2.0F || tx > timeline_x0 + timeline_w + 2.0F) {
                continue;
            }
            dl->AddLine(
                ImVec2(tx, canvas_pos.y + ruler_h - 7.0F),
                ImVec2(tx, canvas_pos.y + ruler_h),
                IM_COL32(150, 165, 185, 190));
            std::array<char, 16U> tick_buf{};
            std::snprintf(tick_buf.data(), tick_buf.size(), "%.1fs", t);
            dl->AddText(
                ImVec2(tx + 2.0F, canvas_pos.y + 3.0F),
                IM_COL32(190, 200, 215, 220),
                tick_buf.data());
        }
        dl->PopClipRect();

        if (!workspace_.curves) {
            // Track rows
            std::size_t row_idx = 0U;
            const auto draw_bar_row = [&](const char* const row_label,
                                          const float t0,
                                          const float t1,
                                          const ImU32 bar_col,
                                          const SequencerEditorUiState::SelectionKind kind,
                                          const std::size_t idx) {
                const float y0 = canvas_pos.y + ruler_h +
                    static_cast<float>(row_idx) * row_h;
                const float y1 = y0 + row_h - 2.0F;
                const bool is_sel =
                    st.selection_kind == kind && st.selected_track_index == idx;
                dl->AddRectFilled(
                    ImVec2(canvas_pos.x, y0),
                    ImVec2(canvas_pos.x + label_col_w - 2.0F, y1),
                    is_sel ? IM_COL32(58, 74, 102, 230) : IM_COL32(30, 34, 42, 210),
                    3.0F);
                dl->AddText(
                    ImVec2(canvas_pos.x + 6.0F, y0 + 3.0F),
                    IM_COL32(230, 235, 245, 240),
                    row_label);

                dl->PushClipRect(
                    ImVec2(timeline_x0, y0),
                    ImVec2(timeline_x0 + timeline_w, y1),
                    true);
                dl->AddRectFilled(
                    ImVec2(timeline_x0, y0),
                    ImVec2(timeline_x0 + timeline_w, y1),
                    (row_idx % 2U) == 0U
                        ? IM_COL32(24, 27, 34, 210)
                        : IM_COL32(28, 31, 39, 210));
                const float bx0 = time_to_x(t0);
                const float bx1 = std::max(bx0 + 6.0F, time_to_x(t1));
                dl->AddRectFilled(
                    ImVec2(bx0, y0 + 2.0F),
                    ImVec2(bx1, y1 - 2.0F),
                    bar_col,
                    3.0F);
                if (is_sel) {
                    dl->AddRect(
                        ImVec2(bx0, y0 + 2.0F),
                        ImVec2(bx1, y1 - 2.0F),
                        IM_COL32(255, 230, 120, 255),
                        3.0F,
                        0,
                        1.5F);
                }
                dl->PopClipRect();

                ImGui::SetCursorScreenPos(ImVec2(canvas_pos.x, y0));
                ImGui::PushID(static_cast<int>(row_idx));
                if (ImGui::InvisibleButton(
                        "##SeqRowHit",
                        ImVec2(label_col_w + timeline_w, row_h))) {
                    st.selection_kind = kind;
                    st.selected_track_index = idx;
                    st.selected_key_index = 0U;
                }
                ImGui::PopID();
                ++row_idx;
            };

            for (std::size_t i = 0U; i < seq.camera_cuts.size(); ++i) {
                std::array<char, 40U> lbl{};
                std::snprintf(lbl.data(), lbl.size(), "Cam Cut #%zu", i);
                draw_bar_row(
                    lbl.data(),
                    seq.camera_cuts[i].start_time,
                    seq.camera_cuts[i].end_time,
                    IM_COL32(72, 160, 232, 225),
                    SequencerEditorUiState::SelectionKind::camera_cut,
                    i);
            }
            for (std::size_t i = 0U; i < seq.camera_shakes.size(); ++i) {
                std::array<char, 40U> lbl{};
                std::snprintf(lbl.data(), lbl.size(), "Cam Shake #%zu", i);
                draw_bar_row(
                    lbl.data(),
                    seq.camera_shakes[i].start_time,
                    seq.camera_shakes[i].start_time + seq.camera_shakes[i].duration,
                    IM_COL32(230, 130, 72, 225),
                    SequencerEditorUiState::SelectionKind::camera_shake,
                    i);
            }
            for (std::size_t i = 0U; i < seq.property_tracks.size(); ++i) {
                const SequencerPropertyTrack& tr = seq.property_tracks[i];
                const float y0 = canvas_pos.y + ruler_h +
                    static_cast<float>(row_idx) * row_h;
                const float y1 = y0 + row_h - 2.0F;
                const bool is_sel =
                    st.selection_kind ==
                        SequencerEditorUiState::SelectionKind::property_track &&
                    st.selected_track_index == i;
                dl->AddRectFilled(
                    ImVec2(canvas_pos.x, y0),
                    ImVec2(canvas_pos.x + label_col_w - 2.0F, y1),
                    is_sel ? IM_COL32(58, 74, 102, 230) : IM_COL32(30, 34, 42, 210),
                    3.0F);
                dl->AddText(
                    ImVec2(canvas_pos.x + 6.0F, y0 + 3.0F),
                    IM_COL32(220, 238, 215, 240),
                    to_token(tr.property).data());
                dl->PushClipRect(
                    ImVec2(timeline_x0, y0),
                    ImVec2(timeline_x0 + timeline_w, y1),
                    true);
                dl->AddRectFilled(
                    ImVec2(timeline_x0, y0),
                    ImVec2(timeline_x0 + timeline_w, y1),
                    (row_idx % 2U) == 0U
                        ? IM_COL32(24, 27, 34, 210)
                        : IM_COL32(28, 31, 39, 210));
                for (std::size_t k = 0U; k < tr.keys.size(); ++k) {
                    const float kx = time_to_x(tr.keys[k].time);
                    const float ky = (y0 + y1) * 0.5F;
                    const bool key_sel = is_sel && st.selected_key_index == k;
                    dl->AddQuadFilled(
                        ImVec2(kx, ky - 5.0F),
                        ImVec2(kx + 5.0F, ky),
                        ImVec2(kx, ky + 5.0F),
                        ImVec2(kx - 5.0F, ky),
                        key_sel
                            ? IM_COL32(255, 232, 96, 255)
                            : IM_COL32(118, 224, 148, 240));
                }
                dl->PopClipRect();
                ImGui::SetCursorScreenPos(ImVec2(canvas_pos.x, y0));
                ImGui::PushID(static_cast<int>(row_idx));
                if (ImGui::InvisibleButton(
                        "##SeqRowPropHit",
                        ImVec2(label_col_w + timeline_w, row_h))) {
                    st.selection_kind =
                        SequencerEditorUiState::SelectionKind::property_track;
                    st.selected_track_index = i;
                    st.selected_key_index = 0U;
                }
                ImGui::PopID();
                ++row_idx;
            }
            for (std::size_t i = 0U; i < seq.animation_clips.size(); ++i) {
                draw_bar_row(
                    seq.animation_clips[i].clip_name.empty()
                        ? "Anim Clip"
                        : seq.animation_clips[i].clip_name.c_str(),
                    seq.animation_clips[i].start_time,
                    seq.animation_clips[i].end_time,
                    IM_COL32(168, 120, 232, 225),
                    SequencerEditorUiState::SelectionKind::animation_clip,
                    i);
            }
            for (std::size_t i = 0U; i < seq.audio_clips.size(); ++i) {
                std::array<char, 40U> lbl{};
                std::snprintf(lbl.data(), lbl.size(), "Audio #%zu", i);
                draw_bar_row(
                    lbl.data(),
                    seq.audio_clips[i].start_time,
                    seq.audio_clips[i].start_time + 1.0F,
                    IM_COL32(72, 205, 195, 225),
                    SequencerEditorUiState::SelectionKind::audio_clip,
                    i);
            }
            for (std::size_t i = 0U; i < seq.subtitles.size(); ++i) {
                std::array<char, 40U> lbl{};
                std::snprintf(lbl.data(), lbl.size(), "Subtitle #%zu", i);
                draw_bar_row(
                    lbl.data(),
                    seq.subtitles[i].start_time,
                    seq.subtitles[i].end_time,
                    IM_COL32(215, 198, 92, 225),
                    SequencerEditorUiState::SelectionKind::subtitle,
                    i);
            }
            for (std::size_t i = 0U; i < seq.event_keys.size(); ++i) {
                draw_bar_row(
                    seq.event_keys[i].event_name.empty()
                        ? "Event"
                        : seq.event_keys[i].event_name.c_str(),
                    seq.event_keys[i].time,
                    seq.event_keys[i].time + 0.15F,
                    IM_COL32(238, 102, 136, 225),
                    SequencerEditorUiState::SelectionKind::event_key,
                    i);
            }
        } else {
            // Curve Editor
            float default_val = 0.0F;
            std::vector<SequencerKeyframe>* const keys =
                resolve_active_curve(st, default_val);
            const ImVec2 plot_min(
                timeline_x0, canvas_pos.y + ruler_h + 4.0F);
            const ImVec2 plot_max(
                timeline_x0 + timeline_w,
                canvas_pos.y + body_height - 16.0F);
            dl->PushClipRect(plot_min, plot_max, true);
            dl->AddRectFilled(plot_min, plot_max, IM_COL32(20, 23, 29, 255));
            dl->AddRect(plot_min, plot_max, IM_COL32(62, 70, 84, 255));
            if (keys == nullptr || plot_max.y <= plot_min.y + 20.0F) {
                dl->AddText(
                    ImVec2(plot_min.x + 12.0F, plot_min.y + 12.0F),
                    IM_COL32(180, 190, 205, 220),
                    "Select a Camera Cut or Property Track to edit its keyframe curve.");
            } else {
                float min_v = default_val - 1.0F;
                float max_v = default_val + 1.0F;
                for (const SequencerKeyframe& k : *keys) {
                    min_v = std::min(min_v, k.value);
                    max_v = std::max(max_v, k.value);
                }
                const float span_v = std::max(max_v - min_v, 0.25F);
                min_v -= span_v * 0.15F;
                max_v += span_v * 0.15F;
                const auto val_to_y = [&](const float v) noexcept {
                    const float n = (v - min_v) / std::max(max_v - min_v, 1.0e-4F);
                    return plot_max.y - n * (plot_max.y - plot_min.y);
                };
                constexpr std::size_t plot_samples = 96U;
                for (std::size_t s = 1U; s <= plot_samples; ++s) {
                    const float t0 = duration *
                        static_cast<float>(s - 1U) /
                        static_cast<float>(plot_samples);
                    const float t1 = duration *
                        static_cast<float>(s) /
                        static_cast<float>(plot_samples);
                    const float v0 = evaluate_sequencer_curve(
                        *keys, t0, default_val);
                    const float v1 = evaluate_sequencer_curve(
                        *keys, t1, default_val);
                    dl->AddLine(
                        ImVec2(time_to_x(t0), val_to_y(v0)),
                        ImVec2(time_to_x(t1), val_to_y(v1)),
                        IM_COL32(92, 204, 255, 240),
                        2.0F);
                }
                const ImVec2 mouse = ImGui::GetIO().MousePos;
                const bool click_plot = ImGui::IsMouseClicked(ImGuiMouseButton_Left);
                for (std::size_t k = 0U; k < keys->size(); ++k) {
                    const ImVec2 kp(
                        time_to_x((*keys)[k].time),
                        val_to_y((*keys)[k].value));
                    const bool is_ksel = st.selected_key_index == k;
                    dl->AddCircleFilled(
                        kp,
                        is_ksel ? 5.5F : 4.0F,
                        is_ksel
                            ? IM_COL32(255, 224, 80, 255)
                            : IM_COL32(130, 235, 160, 240),
                        12);
                    if (click_plot) {
                        const float dx = mouse.x - kp.x;
                        const float dy = mouse.y - kp.y;
                        if (dx * dx + dy * dy <= 64.0F) {
                            st.selected_key_index = k;
                        }
                    }
                }
            }
            dl->PopClipRect();
        }

        // Playhead vertical line
        const float px = time_to_x(st.playhead_seconds);
        if (px >= timeline_x0 && px <= timeline_x0 + timeline_w) {
            dl->AddLine(
                ImVec2(px, canvas_pos.y),
                ImVec2(px, canvas_pos.y + body_height),
                IM_COL32(255, 76, 76, 245),
                2.0F);
        }
    }
    ImGui::EndChild();

    ImGui::SameLine();
    if (ImGui::BeginChild(
            "##SeqTrackInspector",
            ImVec2(inspector_width, body_height),
            true)) {
        using SK = SequencerEditorUiState::SelectionKind;
        if (st.selection_kind == SK::camera_cut &&
            st.selected_track_index < seq.camera_cuts.size()) {
            CameraCutClip& clip = seq.camera_cuts[st.selected_track_index];
            ImGui::Text("Camera Cut #%zu", st.selected_track_index);
            seq_edited |= ImGui::DragFloat("Start##CCStart", &clip.start_time, 0.05F, 0.0F, duration);
            seq_edited |= ImGui::DragFloat("End##CCEnd", &clip.end_time, 0.05F, 0.05F, duration);
            draw_node_uuid_binder("CCCam", "Camera Node", clip.camera_node_uuid, scene, selected_node_, seq_edited);
            draw_node_uuid_binder("CCLook", "Look-At Node", clip.look_at_target_uuid, scene, selected_node_, seq_edited);
            draw_node_uuid_binder("CCRail", "Rail Spline", clip.rail_spline_uuid, scene, selected_node_, seq_edited);
            seq_edited |= ImGui::DragFloat("Default FOV##CCDefFov", &clip.default_fov_degrees, 0.5F, minimum_camera_vertical_fov, maximum_camera_vertical_fov);
            seq_edited |= ImGui::DragFloat("Blend In##CCBI", &clip.blend_in_seconds, 0.05F, 0.0F, 10.0F);
            seq_edited |= ImGui::Checkbox("DoF##CCDof", &clip.dof_enabled);
            ImGui::SameLine();
            seq_edited |= ImGui::Checkbox("Auto Focus##CCAF", &clip.auto_focus_look_at);
            ImGui::SetNextItemWidth(140.0F);
            if (ImGui::BeginCombo("Curve##CCSubCurve", camera_sub_curve_label(st.camera_sub_curve))) {
                for (const auto sub : {
                         SequencerEditorUiState::CameraSubCurve::fov,
                         SequencerEditorUiState::CameraSubCurve::roll,
                         SequencerEditorUiState::CameraSubCurve::exposure,
                         SequencerEditorUiState::CameraSubCurve::focus_distance,
                         SequencerEditorUiState::CameraSubCurve::rail_u}) {
                    if (ImGui::Selectable(camera_sub_curve_label(sub), st.camera_sub_curve == sub)) {
                        st.camera_sub_curve = sub;
                        st.selected_key_index = 0U;
                    }
                }
                ImGui::EndCombo();
            }
            if (ImGui::SmallButton("Delete Cut##DelCC")) {
                seq.camera_cuts.erase(seq.camera_cuts.begin() + static_cast<std::ptrdiff_t>(st.selected_track_index));
                st.selection_kind = SK::none;
                seq_edited = true;
            }
        } else if (st.selection_kind == SK::camera_shake &&
                   st.selected_track_index < seq.camera_shakes.size()) {
            CameraShakeClip& sh = seq.camera_shakes[st.selected_track_index];
            ImGui::Text("Camera Shake #%zu", st.selected_track_index);
            seq_edited |= ImGui::DragFloat("Start##ShStart", &sh.start_time, 0.05F, 0.0F, duration);
            seq_edited |= ImGui::DragFloat("Duration##ShDur", &sh.duration, 0.05F, 0.05F, 30.0F);
            seq_edited |= ImGui::DragFloat3(
                "Pos Amp##ShPos", &sh.params.amplitude_position.x, 0.005F, 0.0F, 5.0F);
            seq_edited |= ImGui::DragFloat3(
                "Rot Amp##ShRot", &sh.params.amplitude_rotation_degrees.x, 0.1F, 0.0F, 45.0F);
            seq_edited |= ImGui::DragFloat(
                "FOV Amp##ShFov", &sh.params.amplitude_fov_degrees, 0.1F, 0.0F, 30.0F);
            seq_edited |= ImGui::DragFloat("Frequency##ShFreq", &sh.params.frequency_hz, 0.5F, 0.5F, 60.0F);
            if (ImGui::SmallButton("Delete Shake##DelSh")) {
                seq.camera_shakes.erase(seq.camera_shakes.begin() + static_cast<std::ptrdiff_t>(st.selected_track_index));
                st.selection_kind = SK::none;
                seq_edited = true;
            }
        } else if (st.selection_kind == SK::property_track &&
                   st.selected_track_index < seq.property_tracks.size()) {
            SequencerPropertyTrack& tr = seq.property_tracks[st.selected_track_index];
            ImGui::Text("Property Track #%zu", st.selected_track_index);
            draw_node_uuid_binder("PTNode", "Target Node", tr.target_node_uuid, scene, selected_node_, seq_edited);
            draw_node_uuid_binder("PTSpline", "Ref Spline", tr.reference_spline_uuid, scene, selected_node_, seq_edited);
            if (ImGui::BeginCombo("Property##PTProp", to_token(tr.property).data())) {
                for (std::uint8_t pi = 0U; pi <= 23U; ++pi) {
                    const auto tgt = static_cast<SequencerPropertyTarget>(pi);
                    if (ImGui::Selectable(to_token(tgt).data(), tr.property == tgt)) {
                        tr.property = tgt;
                        seq_edited = true;
                    }
                }
                ImGui::EndCombo();
            }
            seq_edited |= ImGui::Checkbox("Muted##PTMute", &tr.muted);
            if (ImGui::SmallButton("Delete Track##DelPT")) {
                seq.property_tracks.erase(seq.property_tracks.begin() + static_cast<std::ptrdiff_t>(st.selected_track_index));
                st.selection_kind = SK::none;
                seq_edited = true;
            }
        } else if (st.selection_kind == SK::animation_clip &&
                   st.selected_track_index < seq.animation_clips.size()) {
            SequencerAnimationClip& ac = seq.animation_clips[st.selected_track_index];
            ImGui::Text("Animation Clip #%zu", st.selected_track_index);
            draw_node_uuid_binder("ACNode", "Target Node", ac.target_node_uuid, scene, selected_node_, seq_edited);
            std::array<char, 96U> ac_buf{};
            std::memcpy(ac_buf.data(), ac.clip_name.data(), std::min(ac.clip_name.size(), ac_buf.size() - 1U));
            if (ImGui::InputText("Clip Name##ACName", ac_buf.data(), ac_buf.size())) {
                ac.clip_name = ac_buf.data();
                seq_edited = true;
            }
            seq_edited |= ImGui::DragFloat("Start##ACStart", &ac.start_time, 0.05F, 0.0F, duration);
            seq_edited |= ImGui::DragFloat("End##ACEnd", &ac.end_time, 0.05F, 0.05F, duration);
            seq_edited |= ImGui::DragFloat("Speed##ACSpd", &ac.playback_speed, 0.05F, 0.0F, 10.0F);
            seq_edited |= ImGui::Checkbox("Loop##ACLoop", &ac.looping);
            if (ImGui::SmallButton("Delete Anim##DelAC")) {
                seq.animation_clips.erase(seq.animation_clips.begin() + static_cast<std::ptrdiff_t>(st.selected_track_index));
                st.selection_kind = SK::none;
                seq_edited = true;
            }
        } else if (st.selection_kind == SK::audio_clip &&
                   st.selected_track_index < seq.audio_clips.size()) {
            SequencerAudioClip& au = seq.audio_clips[st.selected_track_index];
            ImGui::Text("Audio Clip #%zu", st.selected_track_index);
            std::array<char, 160U> au_buf{};
            std::memcpy(au_buf.data(), au.audio_asset_path.data(), std::min(au.audio_asset_path.size(), au_buf.size() - 1U));
            if (ImGui::InputText("Asset##AuPath", au_buf.data(), au_buf.size())) {
                au.audio_asset_path = au_buf.data();
                seq_edited = true;
            }
            draw_node_uuid_binder("AuNode", "Spatial Node", au.spatial_node_uuid, scene, selected_node_, seq_edited);
            seq_edited |= ImGui::DragFloat("Start##AuStart", &au.start_time, 0.05F, 0.0F, duration);
            seq_edited |= ImGui::DragFloat("Volume##AuVol", &au.volume, 0.02F, 0.0F, 2.0F);
            seq_edited |= ImGui::Checkbox("Stop on End##AuStop", &au.stop_on_cutscene_end);
            if (ImGui::SmallButton("Delete Audio##DelAu")) {
                seq.audio_clips.erase(seq.audio_clips.begin() + static_cast<std::ptrdiff_t>(st.selected_track_index));
                st.selection_kind = SK::none;
                seq_edited = true;
            }
        } else if (st.selection_kind == SK::subtitle &&
                   st.selected_track_index < seq.subtitles.size()) {
            SequencerSubtitleClip& sub = seq.subtitles[st.selected_track_index];
            ImGui::Text("Subtitle #%zu", st.selected_track_index);
            std::array<char, 96U> sp_buf{};
            std::array<char, 256U> tx_buf{};
            std::memcpy(sp_buf.data(), sub.speaker_key.data(), std::min(sub.speaker_key.size(), sp_buf.size() - 1U));
            std::memcpy(tx_buf.data(), sub.text_key.data(), std::min(sub.text_key.size(), tx_buf.size() - 1U));
            if (ImGui::InputText("Speaker##SubSp", sp_buf.data(), sp_buf.size())) {
                sub.speaker_key = sp_buf.data();
                seq_edited = true;
            }
            if (ImGui::InputText("Text##SubTx", tx_buf.data(), tx_buf.size())) {
                sub.text_key = tx_buf.data();
                seq_edited = true;
            }
            seq_edited |= ImGui::DragFloat("Start##SubStart", &sub.start_time, 0.05F, 0.0F, duration);
            seq_edited |= ImGui::DragFloat("End##SubEnd", &sub.end_time, 0.05F, 0.05F, duration);
            if (ImGui::SmallButton("Delete Sub##DelSub")) {
                seq.subtitles.erase(seq.subtitles.begin() + static_cast<std::ptrdiff_t>(st.selected_track_index));
                st.selection_kind = SK::none;
                seq_edited = true;
            }
        } else if (st.selection_kind == SK::event_key &&
                   st.selected_track_index < seq.event_keys.size()) {
            SequencerEventKey& ev = seq.event_keys[st.selected_track_index];
            ImGui::Text("Event Key #%zu", st.selected_track_index);
            std::array<char, 96U> ev_name{};
            std::array<char, 160U> ev_pay{};
            std::memcpy(ev_name.data(), ev.event_name.data(), std::min(ev.event_name.size(), ev_name.size() - 1U));
            std::memcpy(ev_pay.data(), ev.payload.data(), std::min(ev.payload.size(), ev_pay.size() - 1U));
            if (ImGui::InputText("Name##EvName", ev_name.data(), ev_name.size())) {
                ev.event_name = ev_name.data();
                seq_edited = true;
            }
            if (ImGui::InputText("Payload##EvPay", ev_pay.data(), ev_pay.size())) {
                ev.payload = ev_pay.data();
                seq_edited = true;
            }
            draw_node_uuid_binder("EvNode", "Target Node", ev.target_node_uuid, scene, selected_node_, seq_edited);
            seq_edited |= ImGui::DragFloat("Time##EvTime", &ev.time, 0.05F, 0.0F, duration);
            if (ImGui::SmallButton("Delete Event##DelEv")) {
                seq.event_keys.erase(seq.event_keys.begin() + static_cast<std::ptrdiff_t>(st.selected_track_index));
                st.selection_kind = SK::none;
                seq_edited = true;
            }
        } else {
            ImGui::TextDisabled("Select a track/clip on the timeline.");
        }

        // Keyframe controls for curve-backed tracks
        float dummy_def = 0.0F;
        if (std::vector<SequencerKeyframe>* const curve =
                resolve_active_curve(st, dummy_def);
            curve != nullptr) {
            ImGui::Separator();
            ImGui::Text("Keyframes (%zu)", curve->size());
            if (ImGui::SmallButton("+ Key @ Playhead") &&
                curve->size() < maximum_cutscene_keys_per_track) {
                const float v =
                    evaluate_sequencer_curve(*curve, st.playhead_seconds, dummy_def);
                curve->push_back(SequencerKeyframe{
                    .time = st.playhead_seconds,
                    .value = v,
                });
                sort_and_sanitize_keyframes(*curve, duration);
                seq_edited = true;
            }
            ImGui::SameLine();
            if (ImGui::SmallButton("Auto Tangents")) {
                auto_compute_curve_tangents(*curve);
                seq_edited = true;
            }
            if (!curve->empty()) {
                st.selected_key_index =
                    std::min(st.selected_key_index, curve->size() - 1U);
                int k_idx = static_cast<int>(st.selected_key_index);
                if (ImGui::SliderInt(
                        "Key Index##KeyIdx",
                        &k_idx,
                        0,
                        static_cast<int>(curve->size() - 1U))) {
                    st.selected_key_index = static_cast<std::size_t>(k_idx);
                }
                SequencerKeyframe& kf = (*curve)[st.selected_key_index];
                bool key_time_edited = false;
                key_time_edited |= ImGui::DragFloat(
                    "Key Time##KeyT", &kf.time, 0.02F, 0.0F, duration);
                seq_edited |= ImGui::DragFloat(
                    "Key Value##KeyV", &kf.value, 0.05F);
                if (ImGui::BeginCombo("Interp##KeyInterp", to_token(kf.interp).data())) {
                    for (const CurveInterpMode m : {
                             CurveInterpMode::constant,
                             CurveInterpMode::linear,
                             CurveInterpMode::cubic_hermite,
                             CurveInterpMode::cubic_bezier}) {
                        if (ImGui::Selectable(to_token(m).data(), kf.interp == m)) {
                            kf.interp = m;
                            seq_edited = true;
                        }
                    }
                    ImGui::EndCombo();
                }
                if (kf.interp == CurveInterpMode::cubic_hermite ||
                    kf.interp == CurveInterpMode::cubic_bezier) {
                    seq_edited |= ImGui::DragFloat2(
                        "Tangents##KeyTan", &kf.in_tangent, 0.05F);
                }
                if (kf.interp == CurveInterpMode::cubic_bezier) {
                    seq_edited |= ImGui::DragFloat2(
                        "Weights##KeyWgt", &kf.in_weight, 0.01F, 0.01F, 0.99F);
                }
                if (key_time_edited) {
                    sort_and_sanitize_keyframes(*curve, duration);
                    seq_edited = true;
                }
                if (ImGui::SmallButton("Delete Key##DelKey")) {
                    curve->erase(
                        curve->begin() +
                        static_cast<std::ptrdiff_t>(st.selected_key_index));
                    st.selected_key_index = 0U;
                    seq_edited = true;
                }
            }
        }
    }
    ImGui::EndChild();

    if (seq_edited) {
        st.dirty = true;
        st.needs_preview_eval = st.preview_active;
    }

    ImGui::End();
}

const NavMeshData* EditorUi::editor_navmesh() const noexcept {
    if (navigation_ui_ == nullptr ||
        !navigation_ui_->preview_runtime.has_navmesh()) {
        return nullptr;
    }
    return &navigation_ui_->preview_runtime.navmesh();
}

std::string_view EditorUi::editor_navmesh_relative_path() const noexcept {
    if (navigation_ui_ == nullptr) {
        return {};
    }
    return navigation_ui_->navmesh_relative_path;
}

NavigationStatusSnapshot EditorUi::navigation_status(
    const SceneDocument& scene) const {
    NavigationStatusSnapshot snap{};
    const bool playing = play_state_ != EditorPlayState::edit &&
        gameplay_session_ != nullptr && gameplay_session_->active();
    const NavMeshData* nav = nullptr;
    if (playing) {
        nav = &gameplay_session_->navigation().navmesh();
        snap.runtime_agent_count = gameplay_session_->npc_ai().agents().size();
        snap.active_noise_count =
            gameplay_session_->npc_ai().perception().active_noises().size();
    } else if (navigation_ui_ != nullptr) {
        nav = &navigation_ui_->preview_runtime.navmesh();
    }
    if (nav != nullptr && !nav->polygons.empty()) {
        snap.has_navmesh = true;
        snap.polygon_count = nav->polygons.size();
        snap.portal_count = nav->portals.size();
        snap.off_mesh_link_count = nav->off_mesh_links.size();
    }
    snap.scene_obstacle_count = scene.nav_obstacles().size();
    snap.scene_off_mesh_count = scene.off_mesh_links().size();
    snap.scene_npc_count = scene.npc_ais().size();
    if (navigation_ui_ != nullptr) {
        snap.relative_path = navigation_ui_->navmesh_relative_path;
        snap.has_test_path = navigation_ui_->has_test_path;
        snap.test_path_waypoints = navigation_ui_->last_test_path.waypoint_count;
        snap.test_path_cost = navigation_ui_->last_test_path.total_cost;
        snap.test_path_complete = navigation_ui_->last_test_path.complete;
        snap.test_path_used_off_mesh =
            navigation_ui_->last_test_path.used_off_mesh_link;
    }
    return snap;
}

void EditorUi::open_navmesh_in_panel(const std::string_view relative_path) {
    workspace_.panels.navigation_ai = true;
    std::string err;
    if (!mcp_navigation_load(relative_path, err) && navigation_ui_ != nullptr) {
        navigation_ui_->error = std::move(err);
    }
}

void EditorUi::open_behavior_tree_in_panel(
    SceneDocument& scene,
    const std::string_view relative_path) {
    workspace_.panels.navigation_ai = true;
    if (navigation_ui_ == nullptr) {
        return;
    }
    navigation_ui_->bt_path_buf.fill('\0');
    const std::size_t n = std::min(
        relative_path.size(), navigation_ui_->bt_path_buf.size() - 1U);
    std::memcpy(navigation_ui_->bt_path_buf.data(), relative_path.data(), n);

    BehaviorTreeAsset loaded{};
    std::string err;
    if (!load_behavior_tree_file(
            asset_browser_.root(), relative_path, loaded, err)) {
        navigation_ui_->error = std::move(err);
        navigation_ui_->status.clear();
        return;
    }
    navigation_ui_->bt_id_buf.fill('\0');
    const std::size_t id_n =
        std::min(loaded.id.size(), navigation_ui_->bt_id_buf.size() - 1U);
    std::memcpy(navigation_ui_->bt_id_buf.data(), loaded.id.data(), id_n);

    navigation_ui_->bt_title_buf.fill('\0');
    const std::size_t t_n =
        std::min(loaded.title.size(), navigation_ui_->bt_title_buf.size() - 1U);
    std::memcpy(navigation_ui_->bt_title_buf.data(), loaded.title.data(), t_n);

    static_cast<void>(scene);
    navigation_ui_->error.clear();
    navigation_ui_->status =
        "Loaded Behavior Tree '" + std::string(relative_path) +
        "' (" + std::to_string(loaded.nodes.size()) + " nodes).";
}

bool EditorUi::mcp_navigation_bake(
    const SceneDocument& scene,
    Renderer& renderer,
    const NavMeshBakeSettings* const override_settings,
    std::string& error) {
    error.clear();
    if (navigation_ui_ == nullptr) {
        error = "Navigation UI state is unavailable.";
        return false;
    }
    const NavMeshBakeSettings settings = override_settings != nullptr
        ? sanitize_navmesh_bake_settings(*override_settings)
        : sanitize_navmesh_bake_settings(navigation_ui_->bake_settings);
    navigation_ui_->bake_settings = settings;

    const GameplayRendererBridge bridge = make_gameplay_renderer_bridge(renderer);
    NavMeshData baked{};
    if (!bake_navmesh_from_scene(
            scene,
            settings,
            baked,
            &error,
            bridge.bounds_provider,
            bridge.collision_provider)) {
        if (error.empty()) {
            error = "Failed to bake NavMesh from scene geometry.";
        }
        navigation_ui_->error = error;
        return false;
    }
    navigation_ui_->preview_runtime.set_navmesh(std::move(baked));
    navigation_ui_->preview_runtime.sync_dynamic_obstacles(scene, nullptr);
    navigation_ui_->synced_scene_instance_id = scene.instance_id();
    navigation_ui_->synced_content_revision = scene.content_revision();
    navigation_ui_->synced_structure_revision = scene.structure_revision();
    navigation_ui_->has_test_path = false;
    navigation_ui_->last_test_path = {};
    if (gameplay_session_ != nullptr) {
        gameplay_session_->set_startup_navmesh(
            navigation_ui_->preview_runtime.navmesh());
    }
    navigation_ui_->error.clear();
    const NavMeshData& nav = navigation_ui_->preview_runtime.navmesh();
    navigation_ui_->status =
        "Baked NavMesh: " + std::to_string(nav.polygons.size()) +
        " polys, " + std::to_string(nav.portals.size()) +
        " portals, " + std::to_string(nav.off_mesh_links.size()) +
        " off-mesh links.";
    return true;
}

void EditorUi::mcp_navigation_clear() noexcept {
    if (navigation_ui_ == nullptr) {
        return;
    }
    navigation_ui_->preview_runtime.clear();
    navigation_ui_->navmesh_relative_path.clear();
    navigation_ui_->has_test_path = false;
    navigation_ui_->last_test_path = {};
    if (gameplay_session_ != nullptr) {
        gameplay_session_->set_startup_navmesh(NavMeshData{});
        gameplay_session_->set_startup_navmesh_path({});
    }
    navigation_ui_->error.clear();
    navigation_ui_->status.clear();
}

bool EditorUi::mcp_navigation_save(
    const SceneDocument& scene,
    const std::string_view custom_relative_path,
    std::string& out_saved_path,
    std::string& error) {
    static_cast<void>(scene);
    error.clear();
    out_saved_path.clear();
    if (navigation_ui_ == nullptr ||
        !navigation_ui_->preview_runtime.has_navmesh()) {
        error = "No baked or loaded NavMesh is available to save.";
        return false;
    }
    std::string target(custom_relative_path);
    if (target.empty()) {
        target = navigation_ui_->navmesh_relative_path;
    }
    if (target.empty()) {
        target = navigation_ui_->navmesh_path_buf.data();
    }
    if (target.empty()) {
        target = "navmesh/main.nanenav.json";
    }
    if (!save_navmesh_file(
            navigation_ui_->preview_runtime.navmesh(),
            asset_browser_.root(),
            target,
            error)) {
        navigation_ui_->error = error;
        return false;
    }
    navigation_ui_->navmesh_relative_path = target;
    navigation_ui_->navmesh_path_buf.fill('\0');
    const std::size_t n = std::min(
        target.size(), navigation_ui_->navmesh_path_buf.size() - 1U);
    std::memcpy(navigation_ui_->navmesh_path_buf.data(), target.data(), n);
    if (gameplay_session_ != nullptr) {
        gameplay_session_->set_startup_navmesh_path(target);
    }
    refresh_asset_browser();
    out_saved_path = target;
    navigation_ui_->error.clear();
    navigation_ui_->status = "Saved NavMesh to '" + target + "'.";
    return true;
}

bool EditorUi::mcp_navigation_load(
    const std::string_view relative_path,
    std::string& error) {
    error.clear();
    if (navigation_ui_ == nullptr) {
        error = "Navigation UI state is unavailable.";
        return false;
    }
    NavMeshData loaded{};
    if (!load_navmesh_file(
            asset_browser_.root(), relative_path, loaded, error)) {
        navigation_ui_->error = error;
        return false;
    }
    navigation_ui_->preview_runtime.set_navmesh(std::move(loaded));
    navigation_ui_->navmesh_relative_path = std::string(relative_path);
    navigation_ui_->navmesh_path_buf.fill('\0');
    const std::size_t n = std::min(
        relative_path.size(), navigation_ui_->navmesh_path_buf.size() - 1U);
    std::memcpy(navigation_ui_->navmesh_path_buf.data(), relative_path.data(), n);
    navigation_ui_->synced_scene_instance_id = 0U;
    navigation_ui_->has_test_path = false;
    navigation_ui_->last_test_path = {};
    if (gameplay_session_ != nullptr) {
        gameplay_session_->set_startup_navmesh_path(relative_path);
    }
    navigation_ui_->error.clear();
    const NavMeshData& nav = navigation_ui_->preview_runtime.navmesh();
    navigation_ui_->status =
        "Loaded NavMesh '" + std::string(relative_path) + "' (" +
        std::to_string(nav.polygons.size()) + " polys).";
    return true;
}

bool EditorUi::mcp_navigation_test_path(
    const SceneDocument& scene,
    const glm::vec3 start,
    const glm::vec3 goal,
    NavPath& out_path,
    std::string& error) {
    error.clear();
    out_path = {};
    if (navigation_ui_ == nullptr ||
        !navigation_ui_->preview_runtime.has_navmesh()) {
        error = "Bake or load a NavMesh before testing paths.";
        return false;
    }
    if (!std::isfinite(start.x) || !std::isfinite(start.y) ||
        !std::isfinite(start.z) || !std::isfinite(goal.x) ||
        !std::isfinite(goal.y) || !std::isfinite(goal.z)) {
        error = "Start and goal coordinates must be finite.";
        return false;
    }
    navigation_ui_->preview_runtime.sync_dynamic_obstacles(scene, nullptr);
    navigation_ui_->synced_scene_instance_id = scene.instance_id();
    navigation_ui_->synced_content_revision = scene.content_revision();
    navigation_ui_->synced_structure_revision = scene.structure_revision();
    navigation_ui_->test_start = start;
    navigation_ui_->test_goal = goal;

    NavPathQueryOptions q_opts{};
    q_opts.agent_radius = navigation_ui_->bake_settings.agent_radius;
    q_opts.agent_height = navigation_ui_->bake_settings.agent_height;
    q_opts.allow_off_mesh_links = true;
    q_opts.allow_partial_path = true;
    const bool ok = navigation_ui_->preview_runtime.find_path(
        start, goal, out_path, q_opts);
    navigation_ui_->last_test_path = out_path;
    navigation_ui_->has_test_path = ok;
    if (!ok) {
        error = "No valid path found between start and goal.";
        navigation_ui_->error = error;
        return false;
    }
    navigation_ui_->error.clear();
    navigation_ui_->status =
        "Test path: " + std::to_string(out_path.waypoint_count) +
        " waypoints, cost=" + std::to_string(out_path.total_cost) +
        (out_path.complete ? " (complete)" : " (partial)");
    return true;
}

bool EditorUi::mcp_navigation_create_default_bt(
    const std::string_view custom_relative_path,
    const std::string_view id,
    const std::string_view title,
    std::string& out_saved_path,
    std::string& error) {
    error.clear();
    out_saved_path.clear();
    const std::string_view bt_id =
        id.empty() ? std::string_view("default_tactical") : id;
    const std::string_view bt_title =
        title.empty() ? std::string_view("Default Tactical NPC") : title;
    BehaviorTreeAsset bt = make_default_tactical_behavior_tree(bt_id, bt_title);

    std::string target(custom_relative_path);
    if (target.empty() && navigation_ui_ != nullptr) {
        target = navigation_ui_->bt_path_buf.data();
    }
    if (target.empty()) {
        target = "ai/default_tactical.nanebt.json";
    }
    if (!save_behavior_tree_file(bt, asset_browser_.root(), target, error)) {
        if (navigation_ui_ != nullptr) {
            navigation_ui_->error = error;
        }
        return false;
    }
    if (navigation_ui_ != nullptr) {
        navigation_ui_->bt_path_buf.fill('\0');
        const std::size_t pn =
            std::min(target.size(), navigation_ui_->bt_path_buf.size() - 1U);
        std::memcpy(navigation_ui_->bt_path_buf.data(), target.data(), pn);
        navigation_ui_->error.clear();
        navigation_ui_->status = "Created Behavior Tree '" + target + "'.";
    }
    refresh_asset_browser();
    out_saved_path = std::move(target);
    return true;
}

void EditorUi::build_navigation_ai_panel(
    SceneDocument& scene,
    Renderer& renderer,
    FlyCamera& camera) {
    if (!workspace_.panels.navigation_ai || navigation_ui_ == nullptr) {
        return;
    }
    NavigationEditorUiState& st = *navigation_ui_;

    if (play_state_ == EditorPlayState::edit &&
        st.preview_runtime.has_navmesh() &&
        (st.synced_scene_instance_id != scene.instance_id() ||
         st.synced_content_revision != scene.content_revision() ||
         st.synced_structure_revision != scene.structure_revision())) {
        st.preview_runtime.sync_dynamic_obstacles(scene, nullptr);
        st.synced_scene_instance_id = scene.instance_id();
        st.synced_content_revision = scene.content_revision();
        st.synced_structure_revision = scene.structure_revision();
    }

    ImGui::SetNextWindowSize(
        ImVec2(420.0F, 520.0F), ImGuiCond_FirstUseEver);
    if (!editor_panels::begin("Navigation & AI", &workspace_.panels.navigation_ai, panel_flags())) {
        ImGui::End();
        return;
    }

    const bool editable = play_state_ == EditorPlayState::edit;
    const NavMeshData& active_nav =
        (!editable && gameplay_session_ != nullptr && gameplay_session_->active())
            ? gameplay_session_->navigation().navmesh()
            : st.preview_runtime.navmesh();

    ImGui::Text(
        "NavMesh: %zu polys | %zu portals | %zu off-mesh | %zu NPCs | %zu obstacles",
        active_nav.polygons.size(),
        active_nav.portals.size(),
        active_nav.off_mesh_links.size(),
        static_cast<std::size_t>(scene.npc_ais().size()),
        static_cast<std::size_t>(scene.nav_obstacles().size()));

    if (!st.error.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, IM_COL32(255, 110, 110, 255));
        ImGui::TextWrapped("%s", st.error.c_str());
        ImGui::PopStyleColor();
    } else if (!st.status.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, IM_COL32(140, 235, 175, 255));
        ImGui::TextWrapped("%s", st.status.c_str());
        ImGui::PopStyleColor();
    }

    if (workspace_section("NavMesh Bake & Persistence", workspace_.navmesh)) {
        ImGui::BeginDisabled(!editable);
        ImGui::DragFloat("Cell Size", &st.bake_settings.cell_size, 0.02F, 0.1F, 4.0F, "%.2f m");
        ImGui::DragFloat("Agent Radius", &st.bake_settings.agent_radius, 0.02F, 0.05F, 5.0F, "%.2f m");
        ImGui::DragFloat("Agent Height", &st.bake_settings.agent_height, 0.05F, 0.2F, 10.0F, "%.2f m");
        ImGui::DragFloat("Max Slope (deg)", &st.bake_settings.max_slope_degrees, 0.5F, 1.0F, 85.0F, "%.1f");
        ImGui::DragFloat("Max Step Height", &st.bake_settings.max_step_height, 0.02F, 0.05F, 4.0F, "%.2f m");
        ImGui::Checkbox("Include Terrain", &st.bake_settings.include_terrain);
        ImGui::SameLine();
        ImGui::Checkbox("Custom Bounds", &st.bake_settings.use_custom_bounds);
        if (st.bake_settings.use_custom_bounds) {
            ImGui::DragFloat3("Bounds Min", &st.bake_settings.custom_bounds_min.x, 0.5F, -10000.0F, 10000.0F, "%.1f");
            ImGui::DragFloat3("Bounds Max", &st.bake_settings.custom_bounds_max.x, 0.5F, -10000.0F, 10000.0F, "%.1f");
        }
        int max_cells = static_cast<int>(st.bake_settings.max_grid_cells_per_axis);
        if (ImGui::SliderInt("Max Grid / Axis", &max_cells, 16, 512)) {
            st.bake_settings.max_grid_cells_per_axis =
                static_cast<std::uint32_t>(std::clamp(max_cells, 16, 512));
        }

        if (ImGui::Button("Bake NavMesh##NavBakeBtn")) {
            std::string err;
            static_cast<void>(mcp_navigation_bake(scene, renderer, nullptr, err));
        }
        ImGui::SameLine();
        if (ImGui::Button("Clear##NavClearBtn")) {
            mcp_navigation_clear();
        }
        ImGui::SameLine();
        static_cast<void>(ImGui::Checkbox("Viewport Overlay##NavPanelOverlay", &workspace_.navigation));

        ImGui::InputTextWithHint(
            "NavMesh Path",
            "navmesh/main.nanenav.json",
            st.navmesh_path_buf.data(),
            st.navmesh_path_buf.size());
        if (ImGui::Button("Save .nanenav.json##NavSaveBtn")) {
            std::string saved;
            std::string err;
            static_cast<void>(mcp_navigation_save(
                scene, st.navmesh_path_buf.data(), saved, err));
        }
        ImGui::SameLine();
        if (ImGui::Button("Load .nanenav.json##NavLoadBtn")) {
            std::string err;
            static_cast<void>(
                mcp_navigation_load(st.navmesh_path_buf.data(), err));
        }
        ImGui::EndDisabled();
    }

    if (workspace_section("Pathfinder Test", workspace_.pathfinder)) {
        ImGui::DragFloat3("Start", &st.test_start.x, 0.1F, -5000.0F, 5000.0F, "%.2f");
        if (ImGui::SmallButton("Cam -> Start")) {
            st.test_start = camera.position();
        }
        ImGui::SameLine();
        if (ImGui::SmallButton("Selected -> Goal") && scene.valid(selected_node_)) {
            if (const auto w = scene_world_matrix(scene, selected_node_)) {
                st.test_goal = glm::vec3((*w)[3]);
            }
        }
        ImGui::DragFloat3("Goal", &st.test_goal.x, 0.1F, -5000.0F, 5000.0F, "%.2f");
        if (ImGui::Button("Find Test Path##NavFindTestPath") && editable) {
            NavPath tmp{};
            std::string err;
            static_cast<void>(
                mcp_navigation_test_path(scene, st.test_start, st.test_goal, tmp, err));
        }
        if (st.has_test_path) {
            ImGui::Text(
                "Waypoints: %u | Cost: %.2f | %s%s",
                st.last_test_path.waypoint_count,
                st.last_test_path.total_cost,
                st.last_test_path.complete ? "Complete" : "Partial",
                st.last_test_path.used_off_mesh_link ? " + Off-Mesh" : "");
        }
    }

    if (workspace_section("Behavior Tree & Perception", workspace_.behavior)) {
        ImGui::InputTextWithHint(
            "BT Asset Path",
            "ai/default_tactical.nanebt.json",
            st.bt_path_buf.data(),
            st.bt_path_buf.size());
        ImGui::InputText("BT ID", st.bt_id_buf.data(), st.bt_id_buf.size());
        ImGui::InputText("BT Title", st.bt_title_buf.data(), st.bt_title_buf.size());
        if (ImGui::Button("Create Default Tactical BT##NavCreateBt") && editable) {
            std::string saved;
            std::string err;
            static_cast<void>(mcp_navigation_create_default_bt(
                st.bt_path_buf.data(),
                st.bt_id_buf.data(),
                st.bt_title_buf.data(),
                saved,
                err));
        }
        ImGui::SameLine();
        if (ImGui::Button("Assign to Selected NPC##NavAssignBt") &&
            editable && scene.valid(selected_node_)) {
            if (const auto npc_opt = scene.npc_ai(selected_node_)) {
                NpcAiComponent updated = npc_opt->get();
                if (updated.set_behavior_tree_path(st.bt_path_buf.data())) {
                    checkpoint_scene(scene);
                    updated.mode = NpcAiControlMode::behavior_tree;
                    static_cast<void>(scene.set_npc_ai(selected_node_, updated));
                    st.error.clear();
                    st.status = "Assigned Behavior Tree to selected node.";
                } else {
                    st.error = "Invalid .nanebt.json path.";
                }
            }
        }

        ImGui::Separator();
        ImGui::DragFloat("Noise Loudness", &st.test_noise_loudness, 0.05F, 0.05F, 20.0F, "%.2f");
        ImGui::DragFloat("Noise Radius", &st.test_noise_radius, 0.5F, 0.5F, 500.0F, "%.1f m");
        if (ImGui::Button("Emit AI Noise at Camera##NavEmitNoise") &&
            !editable && gameplay_session_ != nullptr && gameplay_session_->active()) {
            gameplay_session_->emit_ai_noise(
                camera.position(), st.test_noise_loudness, st.test_noise_radius);
            st.status = "Emitted AI noise event.";
        }
        if (!editable && gameplay_session_ != nullptr && gameplay_session_->active()) {
            for (const NpcRuntimeAgent& a : gameplay_session_->npc_ai().agents()) {
                std::string name = "NPC";
                if (const auto nr = scene.node(a.node_id)) {
                    name = nr->get().name;
                }
                ImGui::Text(
                    "%s | %s | HP %.0f | see=%d hear=%d wps=%u",
                    name.c_str(),
                    to_token(a.state).data(),
                    a.health,
                    a.perception.can_see_target ? 1 : 0,
                    a.investigating_noise ? 1 : 0,
                    a.current_path.waypoint_count);
            }
        }
    }

    ImGui::End();
}

void EditorUi::commit_foliage_alpha(SceneDocument& scene, FoliageAlphaSettings settings) {
    if (play_state_ != EditorPlayState::edit || scene.foliage_alpha == settings) return;
    checkpoint_scene(scene);
    scene.foliage_alpha = settings;
    scene.mark_content_changed();
}

void EditorUi::commit_tree_impostors(SceneDocument& scene, const VisibilitySettings& settings) {
    if (play_state_ != EditorPlayState::edit || (scene.spherical_impostors == settings.spherical_impostors &&
        scene.impostor_type == settings.impostor_type &&
        scene.impostor_quality == settings.impostor_quality &&
        scene.impostor_diameter_pixels == settings.impostor_diameter_pixels)) return;
    checkpoint_scene(scene);
    scene.impostor_type = settings.impostor_type;
    scene.impostor_quality = settings.impostor_quality;
    scene.spherical_impostors = settings.spherical_impostors;
    scene.impostor_diameter_pixels = settings.impostor_diameter_pixels;
    scene.mark_content_changed();
}

void EditorUi::set_vegetation_aa(SceneDocument& scene, Renderer& renderer, bool enabled) {
    if (play_state_ == EditorPlayState::edit && scene.vegetation_aa != enabled) {
        checkpoint_scene(scene);
        scene.vegetation_aa = enabled;
        scene.mark_content_changed();
    }
    renderer.set_vegetation_aa(enabled);
}

void EditorUi::build_performance(
    SceneDocument& scene,
    Renderer& renderer,
    const PerformanceSnapshot& performance) {
    ImGui::SetNextWindowSize(
        ImVec2(380.0F, 360.0F), ImGuiCond_FirstUseEver);
    if (!editor_panels::begin("Renderer", nullptr, panel_flags(), [this] {
            ui_kit_.panel_header(EditorIcon::renderer, "RENDERER", "Live frame health and output settings");
        })) {
        ImGui::End();
        return;
    }

    char average_fps[32]{};
    char low_fps[32]{};
    char cpu_time[32]{};
    char gpu_time[32]{};
    std::snprintf(
        average_fps,
        sizeof(average_fps),
        "%.1f FPS",
        performance.average_fps);
    std::snprintf(
        low_fps,
        sizeof(low_fps),
        "%.1f FPS",
        performance.one_percent_low_fps);
    if (performance.average.cpu_frame_ms >= 0.0) {
        std::snprintf(
            cpu_time,
            sizeof(cpu_time),
            "%.3f ms",
            performance.average.cpu_frame_ms);
    } else {
        std::snprintf(cpu_time, sizeof(cpu_time), "N/A");
    }
    if (performance.average.gpu_frame_ms >= 0.0) {
        std::snprintf(
            gpu_time,
            sizeof(gpu_time),
            "%.3f ms",
            performance.average.gpu_frame_ms);
    } else {
        std::snprintf(gpu_time, sizeof(gpu_time), "N/A");
    }

    if (ImGui::BeginTable(
            "PerformanceCards",
            2,
            ImGuiTableFlags_SizingStretchSame |
                ImGuiTableFlags_NoSavedSettings)) {
        ImGui::TableNextRow();
        static_cast<void>(ImGui::TableSetColumnIndex(0));
        ui_kit_.metric_card(
            "AverageFps",
            "AVERAGE",
            average_fps,
            EditorTone::success);
        static_cast<void>(ImGui::TableSetColumnIndex(1));
        ui_kit_.metric_card(
            "LowFps",
            "1% LOW",
            low_fps,
            EditorTone::info);
        ImGui::TableNextRow();
        static_cast<void>(ImGui::TableSetColumnIndex(0));
        ui_kit_.metric_card(
            "CpuTime",
            "CPU FRAME",
            cpu_time,
            EditorTone::warning);
        static_cast<void>(ImGui::TableSetColumnIndex(1));
        ui_kit_.metric_card(
            "GpuTime",
            "GPU FRAME",
            gpu_time,
            EditorTone::purple);
        ImGui::EndTable();
    }

    auto lighting = renderer.lighting_settings();
    if (ImGui::BeginCombo("Tone mapper", to_token(renderer.tone_mapper()).data())) {
        for (const auto mapper : {ToneMapper::reinhard, ToneMapper::gt7}) {
            if (ImGui::Selectable(to_token(mapper).data(), renderer.tone_mapper() == mapper) &&
                mapper != renderer.tone_mapper() && renderer.set_tone_mapper(mapper)) {
                checkpoint_scene(scene);
                scene.tone_mapper = mapper;
                scene.mark_content_changed();
            }
        }
        ImGui::EndCombo();
    }
    if (ImGui::BeginCombo("Subsurface", to_token(renderer.subsurface_mode()).data())) {
        for (const auto mode : {SubsurfaceMode::off, SubsurfaceMode::full_resolution}) {
            if (ImGui::Selectable(to_token(mode).data(), renderer.subsurface_mode() == mode) &&
                mode != renderer.subsurface_mode() && renderer.set_subsurface_mode(mode)) {
                checkpoint_scene(scene);
                scene.subsurface = mode;
                scene.mark_content_changed();
            }
        }
        ImGui::EndCombo();
    }
    auto fog = renderer.fog_settings();
    ImGui::BeginDisabled(!renderer.fog_supported());
    bool fog_changed = ImGui::Checkbox("Atmospheric fog", &fog.enabled);
    if (fog.enabled) {
        fog_changed |= ImGui::ColorEdit3("Fog color", fog.color.data(),
            ImGuiColorEditFlags_Float | ImGuiColorEditFlags_HDR);
        fog_changed |= ImGui::DragFloat("Fog density", &fog.density,
            0.0001F, 0.0F, 1.0F, "%.4f", ImGuiSliderFlags_AlwaysClamp);
        fog_changed |= ImGui::DragFloat("Fog base height", &fog.base_height,
            0.1F, -100'000.0F, 100'000.0F, "%.1f", ImGuiSliderFlags_AlwaysClamp);
        fog_changed |= ImGui::DragFloat("Fog height falloff", &fog.height_falloff,
            0.001F, 0.0F, 10.0F, "%.3f", ImGuiSliderFlags_AlwaysClamp);
        fog_changed |= ImGui::DragFloat("Fog start distance", &fog.start_distance,
            1.0F, 0.0F, std::nextafter(fog.maximum_distance, 0.0F),
            "%.1f", ImGuiSliderFlags_AlwaysClamp);
        fog_changed |= ImGui::DragFloat("Fog maximum distance", &fog.maximum_distance,
            1.0F, std::nextafter(fog.start_distance, 100'001.0F), 100'000.0F,
            "%.1f", ImGuiSliderFlags_AlwaysClamp);
        fog_changed |= ImGui::SliderFloat("Sun scattering", &fog.sun_scattering,
            0.0F, 8.0F, "%.2f", ImGuiSliderFlags_AlwaysClamp);
        ImGui::SetItemTooltip("Volumetric light from the sun or moon. Set fog start distance below the distance to the subject.");
        int directionality = fog.sun_directionality;
        if (ImGui::SliderInt("Sun directionality", &directionality, 0, 90, "%d%%", ImGuiSliderFlags_AlwaysClamp)) {
            fog.sun_directionality = static_cast<std::uint8_t>(directionality);
            fog_changed = true;
        }
        ImGui::SetItemTooltip("Higher values concentrate shafts toward the sun. Lower values spread light across the view.");
        fog_changed |= ImGui::Checkbox("Filter light shafts", &fog.filter_light_shafts);
        ImGui::SetItemTooltip("Blend nearby rays at similar depths to reduce grain and GPU cost. Thin beams may look softer.");
        fog_changed |= ImGui::SliderFloat("Fog maximum opacity", &fog.maximum_opacity,
            0.0F, 1.0F, "%.2f", ImGuiSliderFlags_AlwaysClamp);
    }
    ImGui::EndDisabled();
    if (!renderer.fog_supported()) ImGui::TextDisabled("Atmospheric fog unavailable on this GPU");
    if (fog_changed) {
        for (auto& channel : fog.color) channel = std::clamp(channel, 0.0F, 16.0F);
        if (renderer.set_fog_settings(fog)) {
            checkpoint_scene(scene);
            scene.fog = fog;
            scene.mark_content_changed();
        }
    }
    auto motion_blur = renderer.motion_blur_settings();
    bool motion_blur_changed = false;
    if (ImGui::BeginCombo(
            "Motion blur", to_token(motion_blur.mode).data())) {
        for (const auto mode : {
                 MotionBlurMode::off, MotionBlurMode::camera,
                 MotionBlurMode::objects, MotionBlurMode::all}) {
            if (ImGui::Selectable(
                    to_token(mode).data(), motion_blur.mode == mode)) {
                motion_blur.mode = mode;
                motion_blur_changed = true;
            }
        }
        ImGui::EndCombo();
    }
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
        ImGui::SetTooltip(
            "Depth-aware TileMax/NeighborMax blur. Active mode supports Off, SMAA 1x, or FSR Native AA.");
    }
    if (motion_blur.mode != MotionBlurMode::off) {
        if (ImGui::BeginCombo(
                "Motion blur quality", to_token(motion_blur.quality).data())) {
            for (const auto quality : {
                     MotionBlurQuality::low, MotionBlurQuality::high}) {
                if (ImGui::Selectable(
                        to_token(quality).data(), motion_blur.quality == quality)) {
                    motion_blur.quality = quality;
                    motion_blur_changed = true;
                }
            }
            ImGui::EndCombo();
        }
        if (ImGui::BeginCombo(
                "Motion blur shutter", to_token(motion_blur.shutter).data())) {
            for (const auto shutter : {
                     MotionBlurShutter::centered,
                     MotionBlurShutter::trailing}) {
                if (ImGui::Selectable(
                        to_token(shutter).data(), motion_blur.shutter == shutter)) {
                    motion_blur.shutter = shutter;
                    motion_blur_changed = true;
                }
            }
            ImGui::EndCombo();
        }
        motion_blur_changed |= ImGui::SliderFloat(
            "Shutter angle", &motion_blur.shutter_angle_degrees,
            0.0F, 360.0F, "%.0f deg", ImGuiSliderFlags_AlwaysClamp);
        motion_blur_changed |= ImGui::SliderFloat(
            "Maximum blur radius", &motion_blur.maximum_radius_pixels,
            1.0F, 64.0F, "%.0f px", ImGuiSliderFlags_AlwaysClamp);
        bool camera_fade = motion_blur.camera_fade_end >
            motion_blur.camera_fade_start;
        if (ImGui::Checkbox("Camera depth fade", &camera_fade)) {
            motion_blur.camera_fade_start = camera_fade ? 100.0F : 0.0F;
            motion_blur.camera_fade_end = camera_fade ? 500.0F : 0.0F;
            motion_blur_changed = true;
        }
        if (camera_fade) {
            motion_blur_changed |= ImGui::DragFloat(
                "Camera fade start", &motion_blur.camera_fade_start,
                1.0F, 0.0F, motion_blur.camera_fade_end - 0.01F,
                "%.1f m", ImGuiSliderFlags_AlwaysClamp);
            motion_blur_changed |= ImGui::DragFloat(
                "Camera fade end", &motion_blur.camera_fade_end,
                1.0F, motion_blur.camera_fade_start + 0.01F, 10'000.0F,
                "%.1f m", ImGuiSliderFlags_AlwaysClamp);
        }
    }
    if (motion_blur_changed) {
        static_cast<void>(renderer.set_motion_blur_settings(motion_blur));
    }
    auto exposure = renderer.exposure_settings();
    bool exposure_changed = false;
    if (ImGui::BeginCombo("Exposure", to_token(exposure.mode).data())) {
        for (const auto mode : {ExposureMode::fixed, ExposureMode::automatic}) {
            if (ImGui::Selectable(to_token(mode).data(), exposure.mode == mode)) {
                exposure.mode = mode;
                exposure_changed = true;
            }
        }
        ImGui::EndCombo();
    }
    if (ImGui::BeginCombo("Exposure metering", to_token(exposure.metering).data())) {
        for (const auto metering : {ExposureMetering::uniform, ExposureMetering::center}) {
            if (ImGui::Selectable(to_token(metering).data(), exposure.metering == metering)) {
                exposure.metering = metering;
                exposure_changed = true;
            }
        }
        ImGui::EndCombo();
    }
    exposure_changed |= ImGui::DragFloat(
        "Exposure EV", &exposure.compensation_ev, 0.05F, -24.0F, 24.0F, "%.2f",
        ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_NoRoundToFormat);
    if (exposure.mode == ExposureMode::automatic) {
        exposure_changed |= ImGui::DragFloat(
            "Exposure min EV", &exposure.minimum_ev, 0.05F, -24.0F,
            exposure.maximum_ev, "%.2f", ImGuiSliderFlags_AlwaysClamp);
        exposure_changed |= ImGui::DragFloat(
            "Exposure max EV", &exposure.maximum_ev, 0.05F,
            exposure.minimum_ev, 24.0F, "%.2f", ImGuiSliderFlags_AlwaysClamp);
        exposure_changed |= ImGui::DragFloat(
            "Low percentile", &exposure.low_percentile, 0.001F, 0.0F,
            std::nextafter(exposure.high_percentile, 0.0F), "%.3f",
            ImGuiSliderFlags_AlwaysClamp);
        exposure_changed |= ImGui::DragFloat(
            "High percentile", &exposure.high_percentile, 0.001F,
            std::nextafter(exposure.low_percentile, 1.0F), 1.0F, "%.3f",
            ImGuiSliderFlags_AlwaysClamp);
        exposure_changed |= ImGui::DragFloat(
            "Brighten seconds", &exposure.brighten_seconds, 0.01F, 0.01F, 60.0F,
            "%.2f", ImGuiSliderFlags_AlwaysClamp);
        exposure_changed |= ImGui::DragFloat(
            "Darken seconds", &exposure.darken_seconds, 0.01F, 0.01F, 60.0F,
            "%.2f", ImGuiSliderFlags_AlwaysClamp);
    }
    if (exposure_changed && renderer.set_exposure_settings(exposure)) {
        scene.exposure = exposure;
        scene.mark_content_changed();
    }
    ImGui::TextDisabled(
        "Actual %s, %.3fx, target %.3fx, luminance %.4f",
        to_token(renderer.exposure_mode_actual()).data(),
        renderer.exposure_mode_actual() == ExposureMode::fixed
            ? fixed_exposure_multiplier(renderer.exposure_settings())
            : renderer.exposure_state().exposure,
        renderer.exposure_mode_actual() == ExposureMode::fixed
            ? fixed_exposure_multiplier(renderer.exposure_settings())
            : renderer.exposure_state().target_exposure,
        renderer.exposure_state().average_luminance);

    ColorGrading grading = renderer.color_grading();
    ColorGradingLutSize grading_size = renderer.color_grading_lut_size();
    bool grading_changed = false;
    if (ImGui::BeginCombo("Color grading", to_token(grading).data())) {
        for (const auto mode : {
                 ColorGrading::off, ColorGrading::trilinear,
                 ColorGrading::tetrahedral}) {
            if (ImGui::Selectable(to_token(mode).data(), grading == mode)) {
                grading = mode;
                grading_changed = true;
            }
        }
        ImGui::EndCombo();
    }
    if (ImGui::BeginCombo(
            "Grading LUT size",
            grading_size == ColorGradingLutSize::size_64 ? "64" : "32")) {
        for (const auto size : {
                 ColorGradingLutSize::size_32, ColorGradingLutSize::size_64}) {
            const char* label = size == ColorGradingLutSize::size_64 ? "64" : "32";
            if (ImGui::Selectable(label, grading_size == size)) {
                grading_size = size;
                grading_changed = true;
            }
        }
        ImGui::EndCombo();
    }
    if (grading_changed) {
        static_cast<void>(renderer.set_color_grading(grading, grading_size));
    }
    ImGui::TextDisabled(
        "Actual %s, identity %u^3 RGBA16F",
        to_token(renderer.color_grading_actual()).data(),
        grading_lut_size(renderer.color_grading_lut_size()));
    if (ImGui::BeginCombo("Depth prepass", to_token(renderer.depth_prepass()).data())) {
        for (const auto prepass : {DepthPrepass::automatic, DepthPrepass::off, DepthPrepass::partial, DepthPrepass::full}) {
            if (ImGui::Selectable(to_token(prepass).data(), renderer.depth_prepass() == prepass))
                static_cast<void>(renderer.set_depth_prepass(prepass));
        }
        ImGui::EndCombo();
    }
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort))
        ImGui::SetTooltip("Auto uses full depth for dense foliage and eligible clustered lighting.\n"
                          "Partial covers terrain and primitives. Full includes imported opaque models.");
    if (renderer.depth_prepass_actual() != renderer.depth_prepass()) {
        ImGui::TextDisabled("Actual %s (automatic prepass)",
                            to_token(renderer.depth_prepass_actual()).data());
    }
    const bool clustered = renderer.cluster_lod_enabled();
    if (ImGui::BeginCombo("Geometry LOD", clustered ? "Cluster LOD (CLOD)" : "Mesh LOD")) {
        if (ImGui::Selectable("Mesh LOD", !clustered) && clustered)
            static_cast<void>(renderer.set_cluster_lod(false));
        ImGui::BeginDisabled(!renderer.cluster_lod_supported());
        if (ImGui::Selectable("Cluster LOD (CLOD)", clustered) && !clustered)
            static_cast<void>(renderer.set_cluster_lod(true));
        ImGui::EndDisabled();
        if (!renderer.cluster_lod_supported() && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
            ImGui::SetTooltip("Cluster LOD requires GPU visibility and indirect draw count.");
        ImGui::EndCombo();
    }
    auto lod_settings = renderer.visibility_settings();
    constexpr const char* foliage_modes[] = {"Always", "Up to distance", "Off"};
    int foliage_mode = static_cast<int>(lod_settings.foliage_alpha.mode);
    if (ImGui::Combo("Leaf alpha mask", &foliage_mode, foliage_modes, IM_ARRAYSIZE(foliage_modes))) {
        lod_settings.foliage_alpha.mode = static_cast<FoliageAlphaMode>(foliage_mode);
        renderer.set_visibility_settings(lod_settings);
        commit_foliage_alpha(scene, lod_settings.foliage_alpha);
    }
    ImGui::SetItemTooltip("Applies to leaf cards and their shadows. Baked impostors keep their silhouettes.");
    ImGui::BeginDisabled(lod_settings.foliage_alpha.mode != FoliageAlphaMode::distance);
    if (ImGui::SliderFloat("Leaf alpha distance", &lod_settings.foliage_alpha.distance_m,
                           min_foliage_alpha_distance_m, max_foliage_alpha_distance_m, "%.0f m",
                           ImGuiSliderFlags_Logarithmic | ImGuiSliderFlags_AlwaysClamp)) {
        renderer.set_visibility_settings(lod_settings);
    }
    if (ImGui::IsItemDeactivatedAfterEdit()) commit_foliage_alpha(scene, lod_settings.foliage_alpha);
    ImGui::SetItemTooltip("Leaf cards become solid at this distance from the camera.");
    ImGui::EndDisabled();
    ImGui::BeginDisabled(!lod_settings.lod);
    const auto mesh_stats = renderer.mesh_shader_stats();
    if (mesh_stats.mode != MeshShaderMode::off) {
        bool enabled = mesh_stats.enabled;
        if (ImGui::Checkbox("Mesh shaders", &enabled)) renderer.set_mesh_shader_drawing(enabled);
        ImGui::SetItemTooltip("Switch this session between mesh and indexed drawing at the same camera position.");
        ImGui::SameLine();
        ImGui::TextDisabled("%u vegetation / %u terrain draws",
                            mesh_stats.draw_commands - mesh_stats.terrain_commands, mesh_stats.terrain_commands);
    }
    int type = static_cast<int>(lod_settings.impostor_type);
    if (ImGui::Combo("Impostor type", &type, impostor_labels.data(), static_cast<int>(impostor_labels.size()))) {
        lod_settings.impostor_type = static_cast<ImpostorType>(type);
        lod_settings.spherical_impostors = lod_settings.impostor_type == ImpostorType::spherical;
        renderer.set_visibility_settings(lod_settings);
        commit_tree_impostors(scene, lod_settings);
    }
    ImGui::SetItemTooltip("Per model uses Inspector settings and asset defaults. Missing bakes use mesh geometry.");
    if (is_card(lod_settings.impostor_type) || lod_settings.impostor_type == ImpostorType::per_model) {
        int quality = static_cast<int>(lod_settings.impostor_quality);
        if (ImGui::Combo("Card quality", &quality, "Auto\0Performance\0Balanced\0Quality\0")) {
            lod_settings.impostor_quality = static_cast<ImpostorQuality>(quality);
            renderer.set_visibility_settings(lod_settings);
            commit_tree_impostors(scene, lod_settings);
        }
        ImGui::SetItemTooltip("Auto blends one to three views at 24-32 px and enables parallax at 56-64 px. Spherical uses one view.");
        int debug = static_cast<int>(lod_settings.impostor_debug);
        if (ImGui::Combo("Impostor debug", &debug, "Off\0Wireframe\0Blend weights\0Depth\0Normals\0Quality tiers\0")) {
            lod_settings.impostor_debug = static_cast<ImpostorDebug>(debug);
            renderer.set_visibility_settings(lod_settings);
        }
    }
    const auto& impostor_stats = renderer.visibility_statistics();
    ImGui::TextDisabled("%u visible, %u triangles, %.2f MiB in atlases", impostor_stats.impostors,
        impostor_stats.impostor_triangles, double(impostor_stats.impostor_atlas_bytes)/1048576.0);
    ImGui::BeginDisabled(lod_settings.impostor_type == ImpostorType::off);
    ImGui::TextUnformatted("Impostor switch diameter");
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (ImGui::SliderFloat("##impostor_diameter", &lod_settings.impostor_diameter_pixels,
                           min_impostor_diameter_pixels, max_impostor_diameter_pixels, "%.0f px", ImGuiSliderFlags_AlwaysClamp)) {
        renderer.set_visibility_settings(lod_settings);
    }
    if (ImGui::IsItemDeactivatedAfterEdit()) commit_tree_impostors(scene, lod_settings);
    ImGui::SetItemTooltip("Projected model diameter. Higher values switch to impostors closer to the camera.");
    ImGui::EndDisabled();
    ImGui::BeginDisabled(!renderer.cluster_lod_enabled());
    ImGui::TextUnformatted("CLOD polygon reduction with distance");
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (ImGui::SliderFloat("##polygon_reduction_distance", &lod_settings.cluster_error_pixels,
                           min_lod_error_pixels, max_lod_error_pixels, "%.1f px", ImGuiSliderFlags_AlwaysClamp)) {
        renderer.set_visibility_settings(lod_settings);
    }
    if (ImGui::IsItemDeactivatedAfterEdit() && play_state_ == EditorPlayState::edit &&
        scene.lod_error_pixels != lod_settings.cluster_error_pixels) {
        checkpoint_scene(scene);
        scene.lod_error_pixels = lod_settings.cluster_error_pixels;
        scene.mark_content_changed();
    }
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled | ImGuiHoveredFlags_DelayShort))
        ImGui::SetTooltip("Cluster LOD only. Higher values allow coarser clusters at the same distance.");
    ImGui::EndDisabled();
    ImGui::EndDisabled();
    if (ImGui::BeginCombo("Model LOD fade", to_token(renderer.lod_fade_pattern()).data())) {
        for (const auto pattern : {LodFadePattern::off, LodFadePattern::bayer4, LodFadePattern::bayer8}) {
            if (ImGui::Selectable(to_token(pattern).data(), renderer.lod_fade_pattern() == pattern) &&
                pattern != renderer.lod_fade_pattern() && renderer.set_lod_fade(pattern, renderer.lod_fade_seconds())) {
                checkpoint_scene(scene);
                scene.lod_fade = pattern;
                scene.mark_content_changed();
            }
        }
        ImGui::EndCombo();
    }
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort))
        ImGui::SetTooltip("Ordered Bayer transitions for imported models; terrain LOD remains discrete.");
    float lod_fade_seconds = renderer.lod_fade_seconds();
    if (ImGui::DragFloat("LOD fade seconds", &lod_fade_seconds, 0.01F, 0.05F, 2.0F, "%.2f",
                        ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_NoRoundToFormat)) {
        static_cast<void>(renderer.set_lod_fade(renderer.lod_fade_pattern(), lod_fade_seconds));
    }
    bool lighting_changed = ImGui::Checkbox(renderer.weather().available() ? "Dynamic day and night" : "Sun lighting", &lighting.dynamic);
    lighting_changed |= ImGui::Checkbox("Cache individual shadow cascades", &lighting.cascade_cache);
    ImGui::Text("Shadow depth: %s (%s filter; startup setting)",
                renderer.shadow_depth_format().data(), renderer.shadow_linear_filter() ? "linear" : "nearest");
    std::array<char, 32> shadow_label{};
    std::snprintf(shadow_label.data(), shadow_label.size(), "%u x %u",
                  lighting.shadow_resolution, lighting.shadow_resolution);
    if (ImGui::BeginCombo("Shadow resolution", shadow_label.data())) {
        for (const auto resolution : shadow_resolutions) {
            std::snprintf(shadow_label.data(), shadow_label.size(), "%u x %u", resolution, resolution);
            ImGui::BeginDisabled(!renderer.supports_shadow_resolution(resolution));
            if (ImGui::Selectable(shadow_label.data(), lighting.shadow_resolution == resolution)) {
                lighting.shadow_resolution = resolution;
                lighting_changed = true;
            }
            ImGui::EndDisabled();
        }
        ImGui::EndCombo();
    }
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort))
        ImGui::SetTooltip("Larger maps sharpen shadows and use more GPU memory and rendering time.");
    if (lighting.dynamic)
        ImGui::TextDisabled("4 cascades, %u x %u each", lighting.shadow_resolution / 2,
                            lighting.shadow_resolution / 2);
    if (renderer.weather().available()) {
        if (ImGui::Button("Weather and time of day")) workspace_.panels.weather = true;
    } else if (lighting.dynamic) {
        float hour = static_cast<float>(lighting.hour);
        if (ImGui::SliderFloat("Sun hour", &hour, 0, 23.999F, "%.2f h", ImGuiSliderFlags_AlwaysClamp)) {
            lighting.hour = hour;
            lighting_changed = true;
        }
    }
    lighting_changed |=
        ImGui::SliderFloat("Sky light intensity", &lighting.sky_intensity, 0, 8, "%.2f");
    if (lighting.dynamic) {
        lighting_changed |= ImGui::ColorEdit3("Sun tint", lighting.sun_tint.data(), ImGuiColorEditFlags_Float | ImGuiColorEditFlags_HDR);
        lighting_changed |= ImGui::ColorEdit3("Sky tint", lighting.sky_tint.data(), ImGuiColorEditFlags_Float | ImGuiColorEditFlags_HDR);
    }
    ImGui::BeginDisabled(!renderer.gi_provisioned() || !lighting.dynamic);
    if (ImGui::Checkbox("Voxel indirect lighting", &lighting.voxel_gi)) {
        lighting_changed = true;
    }
    ImGui::BeginDisabled(!lighting.voxel_gi);
    const bool bg_gi_supported = renderer.background_gi_supported();
    bool bg_gi = bg_gi_supported && lighting.background_gi;
    ImGui::BeginDisabled(!bg_gi_supported);
    if (ImGui::Checkbox("Background compute GI", &bg_gi)) {
        lighting.background_gi = bg_gi;
        lighting_changed = true;
    }
    ImGui::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        ImGui::SetTooltip(
            bg_gi_supported
                ? "Run Voxel GI voxelization and probe relighting asynchronously on a dedicated low-priority compute queue."
                : "Dedicated compute queue family is unavailable on this GPU (or disabled via NANE_BG_GI=0). Voxel GI runs on the graphics queue.");
    }
    bool bg_clouds = bg_gi_supported && lighting.background_clouds;
    ImGui::BeginDisabled(!bg_gi_supported);
    if (ImGui::Checkbox("Background compute clouds", &bg_clouds)) {
        lighting.background_clouds = bg_clouds;
        lighting_changed = true;
    }
    ImGui::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        ImGui::SetTooltip(
            bg_gi_supported
                ? "Bake cloud density and shadow caches asynchronously on the dedicated low-priority compute queue."
                : "Dedicated compute queue family is unavailable on this GPU (or disabled via NANE_BG_GI=0). Cloud caches bake on the graphics queue.");
    }
    bool bg_snow = bg_gi_supported && lighting.background_snow;
    ImGui::BeginDisabled(!bg_gi_supported);
    if (ImGui::Checkbox("Background compute snow", &bg_snow)) {
        lighting.background_snow = bg_snow;
        lighting_changed = true;
    }
    ImGui::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        ImGui::SetTooltip(
            bg_gi_supported
                ? "Update adaptive snow geometry and contact patches asynchronously on the dedicated low-priority compute queue."
                : "Dedicated compute queue family is unavailable on this GPU (or disabled via NANE_BG_GI=0). Snow geometry updates on the graphics queue.");
    }
    if (ImGui::SliderFloat("Indirect intensity", &lighting.gi_strength, 0, 4, "%.2f", ImGuiSliderFlags_AlwaysClamp))
        static_cast<void>(renderer.set_lighting_settings(lighting));
    // Preview through the lighting uniform throughout the drag. Publish one
    // scene edit and undo checkpoint when the user releases the control.
    lighting_changed |= ImGui::IsItemDeactivatedAfterEdit() &&
        (!scene.lighting || scene.lighting->gi_strength != lighting.gi_strength);
    ImGui::SetItemTooltip("Scales diffuse skylight and bounced light. 0 removes them. 1 is the default.");
    if (ImGui::SliderFloat("GI distance", &lighting.gi_distance, 0, gi_coverage(lighting.gi_extent),
                           lighting.gi_distance == 0 ? "Auto" : "%.0f m", ImGuiSliderFlags_AlwaysClamp))
        static_cast<void>(renderer.set_lighting_settings(lighting));
    lighting_changed |= ImGui::IsItemDeactivatedAfterEdit() &&
        (!scene.lighting || scene.lighting->gi_distance != lighting.gi_distance);
    ImGui::SetItemTooltip("Distance from the camera. Set to 0 for automatic range. Each cascade doubles the voxel size.");
    ImGui::TextDisabled("GI range %.1f m, near voxel %.2f m", gi_effective_distance(lighting),
                        lighting.gi_extent / gi_resolution);
    ImGui::EndDisabled();
    ImGui::EndDisabled();
    if (lighting_changed) {
        if (!lighting.dynamic) {
            lighting.voxel_gi = false;
        }
        if (renderer.set_lighting_settings(lighting)) {
            checkpoint_scene(scene);
            scene.lighting = lighting;
            scene.mark_content_changed();
        }
    }
    if (scene.baked_probe_volume) {
        bool enabled = scene.baked_probe_volume->enabled;
        if (ImGui::Checkbox("Baked light probe volume", &enabled)) {
            checkpoint_scene(scene);
            scene.baked_probe_volume->enabled = enabled;
            scene.mark_content_changed();
        }
        ImGui::SetItemTooltip("Use baked diffuse lighting inside this volume when voxel GI is off.");
    }
    ImGui::Text("GI geometry %.3f ms, lighting %.3f ms (%s)", performance.average.gpu_voxel_geometry_ms,
                performance.average.gpu_voxel_light_ms,
                renderer.background_gi_enabled() ? "async compute" : "graphics");
    ImGui::Text("GI pending regions: %u", renderer.lighting_statistics().pending_bricks);
    auto visibility = renderer.visibility_settings();
    bool visibility_changed = ImGui::Checkbox("Frustum culling", &visibility.frustum);
    visibility_changed |= ImGui::Checkbox("Occlusion culling", &visibility.occlusion);
    visibility_changed |= ImGui::Checkbox("Mesh and terrain LOD", &visibility.lod);
    visibility_changed |= ImGui::Checkbox("Dynamic object shadows", &visibility.dynamic_shadows);
    if (visibility_changed) {
        renderer.set_visibility_settings(visibility);
    }
    const auto &visible = renderer.visibility_statistics();
    ImGui::Text("Visible: %u / %u (%s)", visible.visible, visible.submitted,
                renderer.visibility_backend());
    ImGui::Text("Rejected: %u frustum, %u occlusion, %u weather", visible.frustum_rejected,
                visible.occlusion_rejected - renderer.weather_rejected(), renderer.weather_rejected());
    ImGui::Text("LOD instances: %u / %u / %u / %u / %u / %u", visible.lod_instances[0],
                visible.lod_instances[1], visible.lod_instances[2], visible.lod_instances[3],
                visible.lod_instances[4], visible.lod_instances[5]);
    ImGui::Text("GPU culling %.3f ms, shadows %.3f ms\nGPU postprocess %.3f ms, display %.3f ms, exposure %.3f ms, SSS %.3f ms, motion blur %.3f ms, depth prepass %.3f ms",
                performance.average.gpu_visibility_ms, performance.average.gpu_shadow_ms,
                performance.average.gpu_postprocess_ms, performance.average.gpu_display_ms,
                performance.average.gpu_exposure_ms,
                performance.average.gpu_subsurface_ms,
                performance.average.gpu_motion_blur_ms,
                performance.average.gpu_depth_prepass_ms);
    ui_kit_.section_header(EditorIcon::renderer, "Output Pipeline");
    bool vegetation_aa = renderer.vegetation_aa_enabled();
    if (ImGui::Checkbox("Vegetation AA", &vegetation_aa))
        set_vegetation_aa(scene, renderer, vegetation_aa);
    ImGui::SetItemTooltip("Smooth edges on models marked Detail AA when full-screen AA and motion blur are off.");
    if (ui_kit_.begin_property_grid("RendererProperties")) {
        ui_kit_.property_row("Present");
        ui_kit_.badge(
            renderer.present_mode_name(),
            EditorTone::info);
        ui_kit_.property_row("Anti-aliasing");
        ImGui::TextUnformatted(
            to_string(renderer.anti_aliasing().method).data());
        ui_kit_.property_row("Quality");
        ImGui::TextUnformatted(
            renderer.anti_aliasing_quality_name().data());
        ui_kit_.end_property_grid();
    }
    if (ui_kit_.action_button(
            "CycleAA",
            EditorIcon::refresh,
            "Cycle AA",
            EditorButtonStyle::secondary)) {
        renderer.cycle_anti_aliasing();
    }
    ImGui::SameLine();
    if (ui_kit_.action_button(
            "IncreaseAAQuality",
            EditorIcon::add,
            "Quality",
            EditorButtonStyle::secondary)) {
        renderer.adjust_anti_aliasing_quality(1);
    }
    ui_kit_.status_text(
        "Editor metrics are isolated from the benchmark executable.",
        EditorTone::neutral);
    ImGui::End();
}

void EditorUi::process_file_commands(
    SceneDocument& scene,
    Renderer& renderer,
    FlyCamera& camera) {
    if (std::exchange(save_as_requested_, false)) {
        save_as_error_.clear();
        std::snprintf(save_as_name_.data(), save_as_name_.size(), "%s", path_to_utf8(scene_path_.filename()).c_str());
        ImGui::OpenPopup("Save scene as");
    }
    if (ImGui::BeginPopupModal("Save scene as", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        if (ImGui::InputText("Filename", save_as_name_.data(), save_as_name_.size())) save_as_error_.clear();
        if (ImGui::Button("Save")) {
            const std::string name(save_as_name_.data());
            if (name.empty() || name == "." || name == ".." || name.back() == '.' ||
                name.back() == ' ' || name.find_first_of("<>:\"/\\|?*") != std::string::npos ||
                std::any_of(name.begin(), name.end(), [](unsigned char c) { return c < 32U; })) {
                save_as_error_ = "Enter a scene filename.";
            } else {
                auto target = asset_browser_.root() / "scenes" / path_from_utf8(name);
                if (target.extension() != ".json") target += ".json";
                std::error_code ec;
                if (std::filesystem::exists(target, ec) && target != scene_path_) {
                    save_as_error_ = "A scene with that name already exists.";
                } else {
                    stop_sequencer_preview(scene, &renderer, &camera);
                    if (save_scene_file(scene, target, save_as_error_)) {
                        scene_path_ = std::move(target);
                        scene_file_name_ = path_to_utf8(scene_path_.filename());
                        saved_content_revision_ = scene.content_revision();
                        saved_structure_revision_ = scene.structure_revision();
                        scene_file_status_ = "Saved " + path_to_utf8(scene_path_);
                        ImGui::CloseCurrentPopup();
                    }
                }
            }
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel")) ImGui::CloseCurrentPopup();
        if (!save_as_error_.empty()) ImGui::TextWrapped("%s", save_as_error_.c_str());
        ImGui::EndPopup();
    }
    if (save_requested_) {
        save_requested_ = false;
        if (play_state_ == EditorPlayState::edit) {
            stop_sequencer_preview(scene, &renderer, &camera);
            save_scene(scene);
        }
    }
    if (open_requested_) {
        open_requested_ = false;
        if (play_state_ == EditorPlayState::edit) {
            if (scene_is_dirty(scene)) {
                open_confirmation_requested_ = true;
            } else {
                stop_sequencer_preview(scene, &renderer, &camera);
                open_scene(scene);
            }
        } else {
            pending_open_scene_path_.clear();
        }
    }
    if (quit_requested_) {
        quit_requested_ = false;
        if (play_state_ != EditorPlayState::edit) {
            stop_play(scene);
        } else {
            stop_sequencer_preview(scene, &renderer, &camera);
        }
        const bool material_dirty =
            material_editor_ != nullptr &&
            material_editor_->dirty;
        if (scene_is_dirty(scene) || material_dirty) {
            quit_confirmation_requested_ = true;
        } else {
            wants_quit_ = true;
        }
    }

    if (open_confirmation_requested_) {
        ImGui::OpenPopup("Open saved scene?");
        open_confirmation_requested_ = false;
    }
    if (ImGui::BeginPopupModal(
            "Open saved scene?",
            nullptr,
            ImGuiWindowFlags_AlwaysAutoResize)) {
        const std::filesystem::path& target_scene_path =
            pending_open_scene_path_.empty()
                ? scene_path_
                : pending_open_scene_path_;
        ImGui::TextUnformatted(
            "Discard the current unsaved changes and open:");
        ImGui::TextWrapped(
            "%s",
            target_scene_path.empty()
                ? "(scene path unavailable)"
                : target_scene_path.string().c_str());
        if (ImGui::Button("Discard and open")) {
            stop_sequencer_preview(scene, &renderer, &camera);
            open_scene(scene);
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel")) {
            pending_open_scene_path_.clear();
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }

    if (quit_confirmation_requested_) {
        ImGui::OpenPopup("Exit editor?");
        quit_confirmation_requested_ = false;
    }
    if (ImGui::BeginPopupModal(
            "Exit editor?",
            nullptr,
            ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::TextUnformatted(
            "The editor has unsaved scene or material changes.");
        if (ImGui::Button("Save and exit")) {
            if (scene_is_dirty(scene)) {
                save_scene(scene);
            }
            bool material_saved = true;
            if (material_editor_ != nullptr &&
                material_editor_->dirty) {
                std::string error;
                material_saved = save_material_document(
                    *material_editor_,
                    asset_browser_.root(),
                    error);
                if (!material_saved) {
                    material_editor_->error =
                        "Save failed: " + error;
                    workspace_.panels.material = true;
                } else {
                    saved_material_update_ =
                        make_saved_material_update(*material_editor_);
                }
            }
            if (!scene_is_dirty(scene) && material_saved) {
                wants_quit_ = true;
                ImGui::CloseCurrentPopup();
            }
        }
        ImGui::SameLine();
        if (ImGui::Button("Discard and exit")) {
            wants_quit_ = true;
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel")) {
            ImGui::CloseCurrentPopup();
        }
        if (!scene_file_status_.empty()) {
            ImGui::Separator();
            ImGui::TextWrapped("%s", scene_file_status_.c_str());
        }
        ImGui::EndPopup();
    }
}

void EditorUi::save_scene(SceneDocument& scene) {
    std::string error;
    static_cast<void>(save_scene_external(scene, error));
}

void EditorUi::open_scene(SceneDocument& scene) {
    stop_sequencer_preview(scene);
    auto target = std::exchange(pending_open_scene_path_, {});
    if (target.empty()) target = scene_path_;
    if (target.empty()) {
        scene_file_status_ =
            "Open failed: scene path is unavailable.";
        return;
    }
    SceneDocument loaded;
    std::string error;
    if (!load_scene_file(target, loaded, error)) {
        scene_file_status_ = "Open failed: " + error;
        return;
    }
    terrain_edit_target_ = {};
    scene_path_ = std::move(target);
    scene_file_name_ = path_to_utf8(scene_path_.filename());
    scene = std::move(loaded);
    pending_model_path_.clear();
    pending_model_name_.clear();
    pending_model_parent_ = {};
    saved_content_revision_ = scene.content_revision();
    saved_structure_revision_ = scene.structure_revision();
    scene_file_status_ =
        "Opened " + scene_path_.string();
    scene_replaced_ = true;
    startup_camera_requested_ = true;
    additional_selection_.clear();
    group_anchor_ = {};
    selected_node_ = {};
    pending_delete_ = {};
    delete_confirmation_ = {};
    pending_reparent_child_ = {};
    pending_reparent_parent_ = {};
    edit_scene_snapshot_.reset();
    inspector_edit_snapshot_.reset();
    history_baseline_.reset();
    undo_history_.clear();
    redo_history_.clear();
    play_state_ = EditorPlayState::edit;
    external_game_window_open_ = false;
    hierarchy_revision_ = 0U;
    name_buffer_node_ = {};
}

bool EditorUi::scene_is_dirty(
    const SceneDocument& scene) const noexcept {
    if (saved_content_revision_ == 0U) {
        return false;
    }
    const SceneDocument& author_scene =
        (sequencer_ui_ != nullptr && sequencer_ui_->baseline_scene.has_value())
            ? *sequencer_ui_->baseline_scene
            : scene;
    return author_scene.content_revision() != saved_content_revision_ ||
        author_scene.structure_revision() !=
            saved_structure_revision_;
}

void EditorUi::finish_history_entry(const SceneDocument& current) {
    if (!history_baseline_) return;
    if (undo_history_.size() == maximum_history_entries) undo_history_.erase(undo_history_.begin());
    undo_history_.emplace_back(*history_baseline_, current);
    history_baseline_.reset();
}

void EditorUi::push_undo_snapshot(SceneDocument snapshot) {
    finish_history_entry(snapshot);
    history_baseline_ = std::move(snapshot);
    redo_history_.clear();
}

void EditorUi::checkpoint_scene(const SceneDocument& scene) {
    push_undo_snapshot(scene);
}

bool EditorUi::apply_history(SceneDocument& scene, const bool redo) {
    stop_sequencer_preview(scene);
    if (play_state_ != EditorPlayState::edit) return false;
    finish_history_entry(scene);
    auto& source = redo ? redo_history_ : undo_history_;
    auto& destination = redo ? undo_history_ : redo_history_;
    if (source.empty()) return false;
    auto restored = source.back().restore(scene);
    SceneHistoryDelta inverse(scene, restored);
    if (destination.size() == maximum_history_entries) destination.erase(destination.begin());
    destination.push_back(std::move(inverse));
    source.pop_back();
    scene = std::move(restored);
    scene_replaced_ = true;
    inspector_edit_snapshot_.reset();
    gizmo_edit_snapshot_.reset();
    additional_selection_.clear();
    group_anchor_ = {};
    selected_node_ = {};
    hierarchy_revision_ = 0U;
    name_buffer_node_ = {};
    scene_file_status_ = redo ? "Redid scene edit." : "Undid scene edit.";
    return true;
}

bool EditorUi::undo_scene(SceneDocument& scene) { return apply_history(scene, false); }
bool EditorUi::redo_scene(SceneDocument& scene) { return apply_history(scene, true); }

bool EditorUi::save_scene_external(
    SceneDocument& scene,
    std::string& error) {
    stop_sequencer_preview(scene);
    error.clear();
    if (play_state_ != EditorPlayState::edit) {
        error = "Scene save is available only in Edit mode.";
    } else if (scene_path_.empty()) {
        error = "Scene path is unavailable.";
    } else if (!save_scene_file(scene, scene_path_, error)) {
        // save_scene_file supplies a detailed error.
    } else {
        saved_content_revision_ = scene.content_revision();
        saved_structure_revision_ = scene.structure_revision();
        scene_file_status_ = "Saved " + scene_path_.string();
        return true;
    }
    scene_file_status_ = "Save failed: " + error;
    return false;
}

bool EditorUi::queue_import_external(
    const std::filesystem::path& source,
    const std::filesystem::path& destination_directory,
    std::string& error) {
    error.clear();
    if (play_state_ != EditorPlayState::edit) {
        error = "Asset import is available only in Edit mode.";
        return false;
    }
    if (!asset_import_enabled_) {
        error = "Asset import requires a writable project checkout.";
        return false;
    }
    if (import_worker_ == nullptr || import_worker_->failed()) {
        error = "The asset import worker is unavailable.";
        return false;
    }
    if (!asset_source_is_supported(source)) {
        error = "The source format is not supported by the asset importer.";
        return false;
    }
    AssetImportWorker::Batch batch{
        .sources = {source},
        .options = ImportAssetOptions{
            .asset_root = asset_browser_.root(),
            .destination_directory = destination_directory,
        },
    };
    if (!import_worker_->submit(std::move(batch))) {
        error = "The bounded asset import queue is full.";
        return false;
    }
    if (import_ui_ != nullptr) {
        import_ui_->status = "MCP asset import queued: " + source.string();
    }
    return true;
}

std::string_view EditorUi::asset_import_status() const noexcept {
    return import_ui_ != nullptr
        ? std::string_view(import_ui_->status)
        : std::string_view{};
}

void EditorUi::apply_deferred_scene_commands(
    SceneDocument& scene) {
    if (agents_ && agents_->claimed()) {
        if (agents_->owner(scene, pending_reparent_child_, true) ||
            agents_->owner(scene, pending_reparent_parent_)) {
            pending_reparent_child_ = {};
            pending_reparent_parent_ = {};
            asset_error_ = "Cannot reparent a reserved branch.";
        }
        if (pending_delete_ && (agents_->owner(scene, pending_delete_, true) ||
            (pending_delete_ == selected_node_ && selection_reserved(scene, true)))) {
            pending_delete_ = {};
            asset_error_ = "Cannot remove a reserved branch.";
        }
    }
    if (play_state_ == EditorPlayState::edit &&
        (scene.valid(pending_duplicate_) ||
         (pending_reparent_child_ && pending_reparent_parent_) ||
         pending_delete_)) {
        stop_sequencer_preview(scene);
    }
    if (play_state_ == EditorPlayState::edit &&
        scene.valid(pending_duplicate_)) {
        if (pending_duplicate_ != selected_node_) static_cast<void>(select_node(scene, pending_duplicate_));
        std::uint32_t duplicated_nodes = 0U;
        std::string duplicate_error;
        if (!duplicate_selection(
                scene, duplicated_nodes, duplicate_error)) {
            asset_error_ = std::move(duplicate_error);
        }
    }
    pending_duplicate_ = {};
    if (play_state_ == EditorPlayState::edit &&
        pending_reparent_child_ &&
        pending_reparent_parent_) {
        checkpoint_scene(scene);
        static_cast<void>(scene.reparent(
            pending_reparent_child_,
            pending_reparent_parent_));
    }
    pending_reparent_child_ = {};
    pending_reparent_parent_ = {};
    if (play_state_ == EditorPlayState::edit &&
        pending_delete_) {
        checkpoint_scene(scene);
        if (pending_delete_ == selected_node_) {
            for (const auto root : selection_roots(scene)) static_cast<void>(scene.destroy_subtree(root));
            additional_selection_.clear();
            group_anchor_ = {};
        } else static_cast<void>(scene.destroy_subtree(pending_delete_));
        prune_selection(scene);
    }
    pending_delete_ = {};
}

void EditorUi::update_camera_input() {
    camera_input_ = {};
    const float mouse_delta_x = std::exchange(pending_mouse_delta_x_, 0.0F);
    const float mouse_delta_y = std::exchange(pending_mouse_delta_y_, 0.0F);
    if (play_state_ != EditorPlayState::edit) {
        if (play_state_ != EditorPlayState::playing ||
            game_mouse_window_id_ == 0U) {
            return;
        }
        // Relative motion is independent of ImGui hover/absolute cursor position.
        camera_input_.mouse_delta_x = mouse_delta_x;
        camera_input_.mouse_delta_y = mouse_delta_y;
        int key_count = 0;
        const bool* const keys = SDL_GetKeyboardState(&key_count);
        const std::span<const bool> keyboard = keys != nullptr && key_count > 0
            ? std::span<const bool>(keys, static_cast<std::size_t>(key_count))
            : std::span<const bool>{};
        const auto key_down = [keyboard](const SDL_Scancode scancode) {
            const auto index = static_cast<std::size_t>(scancode);
            return index < keyboard.size() && keyboard[index];
        };
        camera_input_.forward = key_down(SDL_SCANCODE_W);
        camera_input_.backward = key_down(SDL_SCANCODE_S);
        camera_input_.left = key_down(SDL_SCANCODE_A);
        camera_input_.right = key_down(SDL_SCANCODE_D);
        camera_input_.up = key_down(SDL_SCANCODE_SPACE);
        camera_input_.boost =
            key_down(SDL_SCANCODE_LSHIFT) || key_down(SDL_SCANCODE_RSHIFT);
        return;
    }
    const bool viewport_active =
        (viewport_hovered_ && viewport_focused_) ||
        (external_viewport_hovered_ && external_viewport_focused_);
    if (!viewport_active) {
        return;
    }
    const ImGuiIO& io = ImGui::GetIO();
    if (!(SDL_GetMouseState(nullptr, nullptr) & SDL_BUTTON_RMASK)) return;
    camera_input_.mouse_delta_x = mouse_delta_x;
    camera_input_.mouse_delta_y = mouse_delta_y;
    if (io.WantTextInput) {
        return;
    }
    camera_input_.forward = ImGui::IsKeyDown(ImGuiKey_W);
    camera_input_.backward = ImGui::IsKeyDown(ImGuiKey_S);
    camera_input_.left = ImGui::IsKeyDown(ImGuiKey_A);
    camera_input_.right = ImGui::IsKeyDown(ImGuiKey_D);
    camera_input_.up =
        ImGui::IsKeyDown(ImGuiKey_E) || ImGui::IsKeyDown(ImGuiKey_Space);
    camera_input_.down =
        ImGui::IsKeyDown(ImGuiKey_Q) ||
        ImGui::IsKeyDown(ImGuiKey_LeftCtrl) ||
        ImGui::IsKeyDown(ImGuiKey_RightCtrl);
    camera_input_.boost =
        ImGui::IsKeyDown(ImGuiKey_LeftShift) ||
        ImGui::IsKeyDown(ImGuiKey_RightShift);
}

void EditorUi::set_game_mouse_capture(SDL_Window* const window) noexcept {
    const SDL_WindowID requested_id =
        window != nullptr ? SDL_GetWindowID(window) : 0U;
    game_mouse_capture_requested_ = false;
    if (requested_id == game_mouse_window_id_) {
        return;
    }
    constexpr ImGuiConfigFlags capture_flags =
        ImGuiConfigFlags_NoMouse | ImGuiConfigFlags_NoMouseCursorChange |
        ImGuiConfigFlags_NavEnableKeyboard;
    ImGuiIO& io = ImGui::GetIO();
    if (game_mouse_window_id_ != 0U) {
        if (SDL_Window* const previous = SDL_GetWindowFromID(game_mouse_window_id_);
            previous != nullptr && !SDL_SetWindowRelativeMouseMode(previous, false)) {
            std::fprintf(stderr, "Unable to release game mouse: %s\n", SDL_GetError());
            return;
        }
        io.ConfigFlags = (io.ConfigFlags & ~capture_flags) | game_mouse_saved_config_;
        game_mouse_window_id_ = 0U;
    }
    camera_input_ = {};
    pending_mouse_delta_x_ = 0.0F;
    pending_mouse_delta_y_ = 0.0F;
    if (window == nullptr) {
        if (input_actions_ != nullptr) {
            input_actions_->release_all();
        }
        return;
    }
    if (!SDL_SetWindowRelativeMouseMode(window, true)) {
        std::fprintf(stderr, "Unable to capture game mouse: %s\n", SDL_GetError());
        return;
    }
    game_mouse_window_id_ = requested_id;
    game_mouse_saved_config_ = io.ConfigFlags & capture_flags;
    // SDL owns the hidden cursor while playing; ImGui must not show it or
    // activate editor controls with gameplay clicks/Space.
    io.ConfigFlags = (io.ConfigFlags & ~ImGuiConfigFlags_NavEnableKeyboard) |
        ImGuiConfigFlags_NoMouse | ImGuiConfigFlags_NoMouseCursorChange;
    ImGui::ClearActiveID();
}

void EditorUi::update_play_viewport_mouse(
    const ImVec2 rect_min,
    const ImVec2 rect_max,
    const bool clicked_left,
    const bool hovered) noexcept {
    if (play_state_ != EditorPlayState::playing ||
        gameplay_session_ == nullptr ||
        !gameplay_session_->active()) {
        play_mouse_pos_px_ = glm::vec2(-1.0F, -1.0F);
        play_mouse_left_down_ = false;
        play_mouse_left_pressed_ = false;
        prev_ui_wants_cursor_ = false;
        return;
    }
    const bool ui_wants_cursor =
        gameplay_session_->game_ui().wants_mouse_cursor();
    if (ui_wants_cursor && game_mouse_window_id_ != 0U) {
        set_game_mouse_capture(nullptr);
    }
    prev_ui_wants_cursor_ = ui_wants_cursor;

    const float rw = rect_max.x - rect_min.x;
    const float rh = rect_max.y - rect_min.y;
    if (ui_wants_cursor && rw > 1.0F && rh > 1.0F) {
        const ImVec2 mp = ImGui::GetMousePos();
        if (mp.x >= rect_min.x && mp.x <= rect_max.x &&
            mp.y >= rect_min.y && mp.y <= rect_max.y) {
            const float nx = (mp.x - rect_min.x) / rw;
            const float ny = (mp.y - rect_min.y) / rh;
            const float vp_w = static_cast<float>(std::max(1U, requested_viewport_extent_.width));
            const float vp_h = static_cast<float>(std::max(1U, requested_viewport_extent_.height));
            play_mouse_pos_px_ = glm::vec2(nx * vp_w, ny * vp_h);
        } else {
            play_mouse_pos_px_ = glm::vec2(-1.0F, -1.0F);
        }
        play_mouse_left_down_ = hovered && ImGui::IsMouseDown(ImGuiMouseButton_Left);
        if (clicked_left || (hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Left))) {
            play_mouse_left_pressed_ = true;
        }
    } else {
        play_mouse_pos_px_ = glm::vec2(-1.0F, -1.0F);
        play_mouse_left_down_ = false;
        play_mouse_left_pressed_ = false;
    }
}

void EditorUi::update_game_mouse_capture(const bool viewport_clicked) {
    if (gameplay_session_ != nullptr &&
        gameplay_session_->active() &&
        gameplay_session_->game_ui().wants_mouse_cursor()) {
        return;
    }
    if (play_state_ != EditorPlayState::playing ||
        game_mouse_window_id_ != 0U ||
        (!game_mouse_capture_requested_ && !viewport_clicked)) {
        return;
    }
    SDL_Window* const window = viewport_sdl_window(ImGui::GetWindowViewport());
    if (window == nullptr) {
        return; // A detached ImGui viewport may not have its SDL window yet.
    }
    ImGui::SetWindowFocus();
    if (SDL_GetKeyboardFocus() != window) {
        if (!SDL_RaiseWindow(window)) {
            std::fprintf(stderr, "Unable to focus game viewport: %s\n", SDL_GetError());
        }
        return;
    }
    set_game_mouse_capture(window);
}

GameplayFrameInput EditorUi::gameplay_input(
    const float delta_seconds) noexcept {
    if (play_state_ != EditorPlayState::playing) {
        return {};
    }
    const bool ui_wants_cursor =
        gameplay_session_ != nullptr &&
        gameplay_session_->active() &&
        gameplay_session_->game_ui().wants_mouse_cursor();
    const bool ui_handles_esc =
        gameplay_session_ != nullptr &&
        gameplay_session_->active() &&
        gameplay_session_->game_ui().handles_escape_key();
    const glm::vec2 mouse_px = play_mouse_pos_px_;
    const bool left_down = play_mouse_left_down_;
    const bool left_pressed = std::exchange(play_mouse_left_pressed_, false);
    const bool cutscene_active =
        gameplay_session_ != nullptr &&
        gameplay_session_->active() &&
        gameplay_session_->cutscene_player().active();
    const bool cutscene_captures =
        cutscene_active &&
        gameplay_session_->cutscene_player().captures_input();
    if (input_actions_ != nullptr) {
        if (ui_wants_cursor) {
            if (input_actions_->context() != InputContext::ui) {
                input_actions_->set_context(InputContext::ui);
            }
        } else if (cutscene_captures) {
            if (input_actions_->context() != InputContext::cutscene) {
                input_actions_->set_context(InputContext::cutscene);
            }
        } else if (input_actions_->context() == InputContext::ui ||
                   input_actions_->context() == InputContext::cutscene) {
            input_actions_->set_context(InputContext::gameplay);
        }
        input_actions_->begin_frame(delta_seconds);
        if (!ui_handles_esc && !cutscene_active &&
            input_actions_->action_pressed(InputAction::pause)) {
            set_game_mouse_capture(nullptr);
            play_state_ = EditorPlayState::paused;
            return {};
        }
        if (ui_wants_cursor) {
            return GameplayFrameInput{
                .mouse_pos_px = mouse_px,
                .mouse_left_down = left_down,
                .mouse_left_pressed = left_pressed,
                .display_fps = play_display_fps_,
            };
        }
        if (game_mouse_window_id_ == 0U &&
            !input_actions_->gamepad_state().connected) {
            return GameplayFrameInput{
                .display_fps = play_display_fps_,
            };
        }
        const glm::vec2 move = input_actions_->move_axis();
        const glm::vec2 look = input_actions_->look_delta();
        return GameplayFrameInput{
            .character = CharacterInput{
                .move_axis = move,
                .forward = move.y > 0.1F,
                .backward = move.y < -0.1F,
                .left = move.x < -0.1F,
                .right = move.x > 0.1F,
                .jump = input_actions_->action_down(InputAction::jump),
                .run = input_actions_->action_down(InputAction::run),
                .interact = input_actions_->action_pressed(InputAction::interact),
            },
            .mouse_delta_x = look.x,
            .mouse_delta_y = look.y,
            .mouse_pos_px = mouse_px,
            .mouse_left_down = left_down,
            .mouse_left_pressed = left_pressed,
            .display_fps = play_display_fps_,
        };
    }
    return GameplayFrameInput{
        .character = CharacterInput{
            .forward = camera_input_.forward,
            .backward = camera_input_.backward,
            .left = camera_input_.left,
            .right = camera_input_.right,
            .jump = camera_input_.up,
            .run = camera_input_.boost,
        },
        .mouse_delta_x = camera_input_.mouse_delta_x,
        .mouse_delta_y = camera_input_.mouse_delta_y,
        .mouse_pos_px = mouse_px,
        .mouse_left_down = left_down,
        .mouse_left_pressed = left_pressed,
        .display_fps = play_display_fps_,
    };
}

void EditorUi::start_play(SceneDocument& scene) {
    ++selection_epoch_;
    stop_sequencer_preview(scene);
    if (play_state_ != EditorPlayState::edit) {
        return;
    }
    if (import_activity_pending()) {
        asset_error_ =
            "Close or finish asset import before entering Play.";
        return;
    }
    if (input_actions_ != nullptr) {
        input_actions_->release_all();
        input_actions_->set_context(InputContext::gameplay);
    }
    edit_scene_snapshot_ = scene;
    play_state_ = EditorPlayState::playing;
    game_mouse_capture_requested_ = true;
}

void EditorUi::stop_play(SceneDocument& scene) {
    if (play_state_ == EditorPlayState::edit) {
        return;
    }
    set_game_mouse_capture(nullptr);
    if (audio_engine_ != nullptr) {
        audio_engine_->stop_gameplay_audio();
    }
    if (input_actions_ != nullptr) {
        input_actions_->stop_rumble();
        input_actions_->release_all();
    }
    if (edit_scene_snapshot_) {
        scene = std::move(*edit_scene_snapshot_);
        edit_scene_snapshot_.reset();
        scene_replaced_ = true;
    }
    play_state_ = EditorPlayState::edit;
    external_game_window_open_ = false;
    hierarchy_revision_ = 0U;
    selected_node_ = {};
}

void EditorUi::request_viewport_extent(
    const RenderExtent extent,
    const std::chrono::steady_clock::time_point now) noexcept {
    if (same_extent(extent, pending_viewport_extent_)) {
        return;
    }
    pending_viewport_extent_ = extent;
    viewport_extent_changed_at_ = now;
}

} // namespace nane
