#pragma once

#include "snow_settings.hpp"
#include "project_surface.hpp"
#include <glm/geometric.hpp>
#include <glm/vec3.hpp>

#include <glm/vec2.hpp>
#include <glm/common.hpp>
#include <algorithm>
#include <array>
#include <cmath>
#include <cassert>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace nane {

struct TerrainVertex {
    float position[3];
    std::int16_t normal_x, normal_z;
};
static_assert(sizeof(TerrainVertex) == 16);

// Triangle strip rows run from +Z to -Z.
// The CPU field supplies both the rendered height and synchronous sole contact queries.
class SnowSurface {
public:
    static constexpr int columns = 513;
    static constexpr int rows = 385;
    static constexpr unsigned triangles = 2U * (columns-1) * (rows-1);
    static constexpr unsigned indices = (2U * columns + 1U) * (rows-1) - 1U;
    static constexpr int count = columns * rows;

    // Project tiles reuse the snow vertex format, strip draw and frame fences.
    // A scene with an authored bed keeps exclusive use of its own surface.
    static constexpr int tile_width = SnowTile::width;
    static constexpr unsigned tile_indices = (tile_width*2+1)*(tile_width-1)-1;
    static constexpr int wide_width = WideSnowGrid::width;
    static constexpr unsigned wide_indices = (wide_width*2+1)*(wide_width-1)-1;
    static_assert(tile_width <= wide_width && wide_width <= rows && wide_width <= columns);
    [[nodiscard]] unsigned draw_count() const noexcept {
        return tiled_ ? (wide_ ? wide_indices : tile_indices) : indices;
    }
    [[nodiscard]] unsigned first_index() const noexcept {
        return tiled_ ? indices + (wide_ ? tile_indices : 0U) : 0U;
    }
    static constexpr unsigned patch_stride = (2*SnowPatch::side+1)*(SnowPatch::side-1);
    static constexpr unsigned patch_first = indices+tile_indices+wide_indices;
    static constexpr unsigned vertex_capacity = count+(SnowPatch::fixed_limit+SnowPatch::moving_limit)*SnowPatch::count;
    static_assert(WideSnowGrid::count+SnowTopology::vertex_limit<=count);
    struct Detail {
        std::vector<std::uint32_t> order;
        std::vector<TerrainVertex> points;
        std::uint64_t revision{};
        unsigned triangles{};
        void clear() noexcept {
            if (!order.empty()) ++revision;
            order.clear();
            points.clear();
            triangles=0;
        }
        [[nodiscard]] static bool valid(const SnowTopology& mesh, unsigned& faces) noexcept {
            if (mesh.extra.size()>SnowTopology::vertex_limit || mesh.indices.size()>SnowTopology::index_limit)
                return false;
            for (const auto& v : mesh.extra)
                if (!(std::abs(v.position.x)<=100000.F && std::abs(v.position.z)<=100000.F &&
                      std::abs(v.position.y)<=100000.F && glm::dot(v.normal_xz,v.normal_xz)<=1.00001F)) return false;
            const auto limit=WideSnowGrid::count+mesh.extra.size();
            unsigned run=0;
            faces=0;
            for (auto index : mesh.indices) {
                if (index==UINT32_MAX) { run=0; continue; }
                if (index>=limit) return false;
                if (++run>=3) ++faces;
            }
            return faces!=0;
        }
        void replace(const SnowTopology& mesh,unsigned faces) noexcept {
            ++revision;
            triangles=faces;
            order.assign(mesh.indices.begin(),mesh.indices.end());
            points.clear();
            for (const auto& v : mesh.extra) {
                const auto n=v.normal_xz;
                points.push_back({{v.position.x,v.position.y,v.position.z},
                    static_cast<std::int16_t>(std::lround(n.x*511.F)*64+(v.soil>>3)*2+1),
                    static_cast<std::int16_t>(std::lround(n.y*1023.F)*32+(v.compaction>>3))});
            }
        }
    };
    [[nodiscard]] const Detail& detail() const noexcept {return detail_;}
    struct Batch {
        std::vector<TerrainVertex> vertices;
        std::uint64_t revision{};
        int offset{};
        unsigned size() const noexcept { return static_cast<unsigned>(vertices.size()/SnowPatch::count); }
        void replace(std::span<const SnowPatch> patches) noexcept {
            ++revision;
            vertices.clear();
            for (const auto& patch : patches) for (const auto& v : patch.vertices) {
                const auto n = v.normal_xz;
                vertices.push_back({{v.position.x,v.position.y,v.position.z},
                    static_cast<std::int16_t>(std::lround(n.x*511.F)*64+(v.downward?2:0)),
                    static_cast<std::int16_t>(std::lround(n.y*1023.F)*32)});
            }
        }
    };
    [[nodiscard]] const auto& batches() const noexcept { return batches_; }
    struct Packet {
        std::vector<std::byte> data;
        unsigned patches{};
        std::uint64_t revision{};
        // configure() reserves the bounded packet. set_work() rejects any
        // update that would allocate in the noexcept submission callback.
        void set(std::span<const std::byte> bytes,unsigned count) noexcept {
            data.assign(bytes.begin(),bytes.end());
            patches=count;
            ++revision;
        }
    };
    [[nodiscard]] const auto& packets() const noexcept { return packets_; }
    [[nodiscard]] bool programmed() const noexcept {return programmed_;}
    [[nodiscard]] bool drawable() const noexcept { return enabled() || patch_count(); }
    [[nodiscard]] unsigned patch_count() const noexcept {
        return batches_[0].size()+batches_[1].size()+packets_[1].patches+packets_[2].patches;
    }
    [[nodiscard]] unsigned triangle_count() const noexcept {
        const auto side = tile_side()-1;
        const auto grid = computed() ? computed_triangles_ : !detail_.order.empty() ? detail_.triangles :
                          tiled_ ? 2U*side*side : settings_.enabled ? triangles : 0U;
        return grid + patch_count()*2U*(SnowPatch::side-1)*(SnowPatch::side-1);
    }

    void configure(const SnowSurfaceSettings& settings, bool allow_tile = false,bool allow_work=false) {
        if (!settings.valid()) return;
        if (tiled_) { tiled_ = false; ++revision_; }
        tile_ready_ = allow_tile && !settings.enabled;
        work_ready_=tile_ready_ && allow_work;
        clear_work();
        if(work_ready_) for(unsigned i=0;i<3;++i) packets_[i].data.reserve(SnowWork::capacity[i]);
        detail_.clear();
        for (auto& batch : batches_) batch.replace({});
        if (tile_ready_) {
            vertices_.resize(WideSnowGrid::count);
            samples_.resize(WideSnowGrid::count);
            detail_.order.reserve(SnowTopology::index_limit);
            detail_.points.reserve(SnowTopology::vertex_limit);
            batches_[0].offset = count;
            batches_[1].offset = count + SnowPatch::fixed_limit*SnowPatch::count;
            batches_[0].vertices.reserve(SnowPatch::fixed_limit*SnowPatch::count);
            batches_[1].vertices.reserve(SnowPatch::moving_limit*SnowPatch::count);
        }
        if (settings == settings_) return;
        if (!settings.enabled) {
            settings_ = settings;
            rest_heights_.clear();
            if (!tile_ready_) vertices_.clear();
            return;
        }
        rest_heights_.resize(count);
        vertices_.resize(count);
        settings_ = settings;
        spacing_ = {settings.size[0] / (columns - 1), settings.size[1] / (rows - 1)};
        corner_ = {settings.center[0] - settings.size[0] * 0.5F, settings.center[2] + settings.size[1] * 0.5F};
        for (int row = 0; row < rows; ++row) {
            for (int col = 0; col < columns; ++col) {
                const auto i = index(col,row);
                const float x = corner_.x + col * spacing_.x, z = corner_.y - row * spacing_.y;
                const float edge = std::min({col * spacing_.x, (columns - 1 - col) * spacing_.x,
                                             row * spacing_.y, (rows - 1 - row) * spacing_.y});
                const float drift = 1.0F + 0.31F * std::sin(x * 0.73F + z * 0.28F)
                    + 0.17F * std::cos(z * 1.35F - x * 0.43F) + 0.05F * std::sin(5.0F * z + std::sin(1.2F * x));
                const float rest = settings.center[1] + settings.depth * drift * glm::smoothstep(0.0F, 0.65F, edge);
                rest_heights_[i] = rest;
                vertices_[i] = {{x, rest, z}, 0, 0};
            }
        }
        reset();
    }

    [[nodiscard]] bool enabled() const noexcept { return settings_.enabled || tiled_; }
    [[nodiscard]] bool computed() const noexcept { return tiled_ && computed_; }
    [[nodiscard]] glm::vec2 tile_corner() const noexcept { return corner_; }
    [[nodiscard]] float tile_pitch() const noexcept { return spacing_.x; }
    void completed_mesh(unsigned faces) noexcept { computed_triangles_=faces; }
    [[nodiscard]] unsigned grid_triangles() const noexcept {
        return triangle_count()-patch_count()*2U*(SnowPatch::side-1)*(SnowPatch::side-1);
    }
    [[nodiscard]] std::span<const SnowPrint> changed_samples(std::uint64_t since, std::size_t& first) const noexcept {
        if (!computed() || since==revision_) return {};
        std::size_t begin=0,end=wide_width;
        while (begin<end && row_revision_[begin]<=since) ++begin;
        while (end>begin && row_revision_[end-1]<=since) --end;
        first=begin*wide_width;
        return std::span{samples_}.subspan(first,(end-begin)*wide_width);
    }

    bool set_tile(SnowTile tile) noexcept {
        if(tile.first_row==SnowTile::work_update) return set_work(tile.layers);
        const bool custom=tile.first_row==SnowTile::mesh_update;
        const bool compute=tile.first_row==SnowTile::compute_update;
        if (!compute && !custom && tile.first_row != SnowTile::layer_update) {
            if (!set_grid(tile)) return false;
            clear_work();
            detail_.clear();
            if (tile.samples.empty()) for (auto& batch : batches_) batch.replace({});
            return true;
        }
        if (!tile_ready_ || !tile.layers) return false;
        const auto& layers = *tile.layers;
        if (compute && (!layers.update_bed || !layers.bed.fine_center || !layers.bed.wide ||
                        layers.bed.first_row<0 || layers.bed.samples.empty() || layers.topology)) return false;
        const auto valid = [](std::span<const SnowPatch> patches, unsigned limit) {
            if (patches.size()>limit) return false;
            for (const auto& patch : patches) for (const auto& v : patch.vertices) {
                if (!(std::abs(v.position.x)<=100000.F && std::abs(v.position.y)<=100000.F &&
                      std::abs(v.position.z)<=100000.F && glm::dot(v.normal_xz,v.normal_xz)<=1.00001F)) return false;
            }
            return true;
        };
        if ((layers.update_fixed && !valid(layers.fixed, SnowPatch::fixed_limit)) ||
            (layers.update_moving && !valid(layers.moving, SnowPatch::moving_limit))) return false;
        unsigned faces=0;
        if (custom && (!layers.update_bed || !layers.topology || !layers.bed.wide ||
            layers.bed.first_row<0 || layers.bed.samples.empty() || !Detail::valid(*layers.topology,faces))) return false;
        if (layers.update_bed) {
            if (layers.bed.first_row<0 || !set_grid(layers.bed,compute)) return false;
            clear_work();
            if (custom) detail_.replace(*layers.topology,faces);
            else detail_.clear();
        }
        if (layers.update_fixed) batches_[0].replace(layers.fixed);
        if (layers.update_moving) batches_[1].replace(layers.moving);
        return true;
    }

private:
    std::array<Packet,3> packets_;
    bool programmed_{},work_ready_{};
    void clear_work() noexcept {
        if(!programmed_) return;
        for(auto& packet:packets_) packet.set({},0);
        programmed_=false;
    }
    bool set_work(const SnowLayers* layer) noexcept {
        if(!work_ready_ || !layer || !layer->work || layer->topology) return false;
        const auto& w=*layer->work;
        const bool start=!programmed_;
        if(start && !(layer->update_bed && layer->update_fixed && layer->update_moving)) return false;
        if(w.fixed>SnowPatch::fixed_limit || w.moving>SnowPatch::moving_limit) return false;
        for(unsigned i=0;i<3;++i)
            if(w.packets[i].size()>SnowWork::capacity[i] || w.packets[i].size()>packets_[i].data.capacity() ||
               w.packets[i].size()%16) return false;
        if((layer->update_fixed && w.fixed && w.packets[1].empty()) ||
           (layer->update_moving && w.moving && w.packets[2].empty()) ||
           ((layer->update_bed || w.update_contacts) && w.packets[0].empty())) return false;
        if(layer->update_bed) {
            const auto& bed=layer->bed;
            if(bed.first_row!=0 || !bed.wide || !bed.fine_center || bed.samples.size()!=WideSnowGrid::count ||
               !set_grid(bed,true)) return false;
        }
        if(start) {
            for(auto& batch:batches_) batch.replace({});
            detail_.clear();
        }
        programmed_=true;
        if(w.update_contacts || layer->update_bed) packets_[0].set(w.packets[0],0);
        if(layer->update_fixed) packets_[1].set(w.packets[1],w.fixed);
        if(layer->update_moving) packets_[2].set(w.packets[2],w.moving);
        return true;
    }
    Detail detail_{};
    std::array<Batch,2> batches_{};
    std::vector<SnowPrint> samples_;
    bool computed_{};
    unsigned computed_triangles_{};
    bool set_grid(SnowTile tile,bool compute=false) noexcept {
        if (tile.samples.empty()) {
            if (tiled_) { tiled_ = false; ++revision_; }
            return true;
        }
        const int side = tile.wide ? wide_width : tile_width;
        if (!tile_ready_ || !tile.valid() ||
            (tile.samples.size()!=static_cast<std::size_t>(side*side) &&
             (!tiled_ || computed_!=compute || tile.wide!=wide_ || tile.fine_center!=fine_center_ || tile.corner!=corner_ || tile.spacing!=spacing_.x))) return false;
        for (const auto& s : tile.samples) if (!(std::abs(s.height) <= 100000.F)) return false;
        tiled_ = true;
        computed_=compute;
        wide_ = tile.wide;
        fine_center_ = tile.fine_center;
        corner_ = tile.corner;
        spacing_ = glm::vec2(tile.spacing);
        const int start = tile.first_row;
        const int end = start + static_cast<int>(tile.samples.size()/side);
        if (compute) {
            std::copy(tile.samples.begin(),tile.samples.end(),samples_.begin()+start*side);
            ++revision_;
            std::fill(row_revision_.begin()+start,row_revision_.begin()+end,revision_);
            return true;
        }
        const auto offset = [&](int i) {
            return fine_center_ ? ContactSnowGrid::offset(i) : wide_ ? WideSnowGrid::offset(i) : i;
        };
        std::array<float, wide_width> world_x, scale;
        for (int i=0; i<side; ++i) {
            world_x[i]=corner_.x+offset(i)*tile.spacing;
            scale[i]=1.F/((offset(std::min(side-1,i+1))-offset(std::max(0,i-1)))*tile.spacing);
        }
        for (int z=start; z<end; ++z) {
            const float world_z = corner_.y-offset(z)*spacing_.y;
            for (int x=0; x<side; ++x) {
                const auto& s = tile.samples[(z-start)*side+x];
                vertices_[z*side+x] = {{world_x[x],s.height,world_z},
                    static_cast<std::int16_t>((s.soil>>3)*2+1),static_cast<std::int16_t>(s.compaction>>3)};
            }
        }
        ++revision_;
        // Differentiate in world metres across the band boundaries.
        const auto y = [&](int x,int z) { return vertices_[z*side+x].position[1]; };
        for (int z=std::max(start-1,0); z<std::min(end+1,side); ++z) {
            row_revision_[z] = revision_;
            const int za=std::max(0,z-1), zb=std::min(side-1,z+1);
            const float scale_z=scale[z];
            for (int x=0; x<side; ++x) {
                const int xa=std::max(0,x-1), xb=std::min(side-1,x+1);
                const float scale_x=scale[x];
                auto& v=vertices_[z*side+x];
                const auto n=glm::normalize(glm::vec3{
                    (y(xa,z)-y(xb,z))*scale_x,1.F,(y(x,zb)-y(x,za))*scale_z});
                v.normal_x=static_cast<std::int16_t>(std::lround(n.x*511.F)*64+(v.normal_x&63));
                v.normal_z=static_cast<std::int16_t>(std::lround(n.z*1023.F)*32+(v.normal_z&31));
            }
        }
        return true;
    }

public:
    void reset() noexcept {
        if (!settings_.enabled) return;
        disturbed_ = {};
        refill_pending_ = 0;
        for (int i = 0; i < count; ++i) vertices_[i].position[1] = rest_heights_[i];
        update_normals({0, columns - 1, 0, rows - 1});
    }

    [[nodiscard]] std::optional<float> height(glm::vec2 xz) const noexcept {
        if (!enabled()) return {};
        const auto g = grid(xz);
        const int w = tiled_ ? tile_side() : columns, h = tiled_ ? tile_side() : rows;
        if (!(g.x >= 0 && g.y >= 0 && g.x <= w - 1 && g.y <= h - 1)) return {};
        const int x = std::min(static_cast<int>(g.x), w - 2), z = std::min(static_cast<int>(g.y), h - 2);
        const float u = g.x - x, v = g.y - z;
        const auto i = z*w+x;
        const auto sample=[&](int k){return computed()?samples_[k].height:vertices_[k].position[1];};
        const float a=sample(i), b=sample(i+1), c=sample(i+w), d=sample(i+w+1);
        // Terrain strip has the diagonal from top-left to bottom-right.
        return u > v ? a + u*(b-a) + v*(d-b) : a + v*(c-a) + u*(d-c);
    }

    bool press(glm::vec3 sole, glm::vec2 forward, float pressure) noexcept {
        if (!settings_.enabled) return false; // Project contacts are stamped by the tile owner.
        const glm::vec2 center{sole.x, sole.z};
        const auto top = height(center);
        const float heading_length = glm::length(forward);
        if (!top || !(sole.y >= settings_.center[1] - 0.08F && sole.y <= *top + 0.06F) ||
            !(heading_length > 0.0001F && std::isfinite(heading_length)) || !(pressure > 0 && pressure <= 1)) return false;
        forward /= heading_length;
        const glm::vec2 right{forward.y, -forward.x};
        const auto g = grid(center);
        constexpr float reach = 0.27F;
        const Rect r{std::max(0, static_cast<int>(std::floor(g.x - reach/spacing_.x))),
            std::min(columns-1, static_cast<int>(std::ceil(g.x + reach/spacing_.x))),
            std::max(0, static_cast<int>(std::floor(g.y - reach/spacing_.y))),
            std::min(rows-1, static_cast<int>(std::ceil(g.y + reach/spacing_.y)))};
        bool changed = false;
        for (int z = r.z0; z <= r.z1; ++z) {
            for (int x = r.x0; x <= r.x1; ++x) {
                const auto i = index(x,z);
                auto& p = vertices_[i].position;
                const glm::vec2 rel{p[0] - center.x, p[2] - center.y};
                const float along = glm::dot(rel, forward);
                const float width = std::lerp(0.061F, 0.084F, glm::smoothstep(-0.09F, 0.08F, along));
                // Rounded heel and broader toe; the annulus receives displaced powder.
                const float side = glm::dot(rel, right) / width;
                const float end = std::max(std::abs(along) - 0.075F, 0.0F) / 0.086F;
                const float radius = std::sqrt(side*side + end*end);
                if (radius >= 1.62F) continue;
                const float rest = rest_heights_[i];
                const float loose = rest - settings_.center[1];
                const float bowl = 1.0F - glm::smoothstep(0.55F, 1.10F, radius);
                const float rim = 1.0F - std::min(1.0F, std::abs(radius - 1.32F) / 0.30F);
                const float before = p[1];
                // A boot loads its heel and forefoot more heavily than its arch.
                const float arch = glm::smoothstep(-0.080F, -0.032F, along) * (1.0F - glm::smoothstep(-0.015F, 0.045F, along));
                const float load = (1.0F - 0.28F*arch) * pressure;
                if (bowl > 0) p[1] = std::min(before, rest - std::min(0.15F, loose * 0.82F) * load * bowl);
                else if (before >= rest) p[1] = std::max(before, rest + std::min(0.036F, loose * 0.19F) * pressure * rim);
                changed |= p[1] != before;
            }
        }
        if (changed) {
            disturbed_.include(r);
            update_normals(r);
        }
        return changed;
    }

    void refill(float metres) noexcept {
        if (!settings_.enabled || disturbed_.empty() || !(metres > 0)) return;
        refill_pending_ += metres;
        if (refill_pending_ < 0.003F) return;
        bool remains = false;
        for (int z = disturbed_.z0; z <= disturbed_.z1; ++z) {
            for (int x = disturbed_.x0; x <= disturbed_.x1; ++x) {
                const auto i = index(x,z);
                auto& h = vertices_[i].position[1];
                h += std::clamp(rest_heights_[i] - h, -refill_pending_, refill_pending_);
                remains |= h != rest_heights_[i];
            }
        }
        update_normals(disturbed_);
        refill_pending_ = 0;
        if (!remains) disturbed_ = {};
    }

    [[nodiscard]] std::uint64_t revision() const noexcept { return revision_; }
    [[nodiscard]] std::span<const TerrainVertex> changed_vertices(std::uint64_t since, std::size_t& first) const noexcept {
        if (computed() || !enabled() || since == revision_) return {};
        std::size_t begin = 0, end = tiled_ ? tile_side() : rows;
        while (begin < end && row_revision_[begin] <= since) ++begin;
        while (end > begin && row_revision_[end - 1] <= since) --end;
        const auto stride = tiled_ ? tile_side() : columns;
        first = begin * stride;
        return std::span{vertices_}.subspan(first, (end - begin) * stride);
    }

private:
    struct Rect {
        int x0 = columns, x1 = -1, z0 = rows, z1 = -1;
        bool empty() const noexcept { return x0 > x1; }
        void include(Rect r) noexcept {
            x0 = std::min(x0,r.x0); x1 = std::max(x1,r.x1);
            z0 = std::min(z0,r.z0); z1 = std::max(z1,r.z1);
        }
    };
    int tile_side() const noexcept { return wide_ ? wide_width : tile_width; }
    glm::vec2 grid(glm::vec2 p) const noexcept {
        const glm::vec2 q{(p.x-corner_.x)/spacing_.x, (corner_.y-p.y)/spacing_.y};
        if (tiled_ && fine_center_) return {ContactSnowGrid::coordinate(q.x),ContactSnowGrid::coordinate(q.y)};
        return tiled_ && wide_ ? glm::vec2{WideSnowGrid::coordinate(q.x),WideSnowGrid::coordinate(q.y)} : q;
    }
    static std::size_t index(int x, int z) noexcept {
        assert(x >= 0 && x < columns && z >= 0 && z < rows);
        return static_cast<std::size_t>(z) * columns + static_cast<std::size_t>(x);
    }
    float elevation(int x, int z) const noexcept { return vertices_[index(x,z)].position[1]; }
    void update_normals(Rect r) noexcept {
        ++revision_;
        for (int z = std::max(0,r.z0-1); z <= std::min(rows-1,r.z1+1); ++z) {
            row_revision_[z] = revision_;
            const int za = std::max(0,z-1), zb = std::min(rows-1,z+1);
            for (int x = std::max(0,r.x0-1); x <= std::min(columns-1,r.x1+1); ++x) {
                const int xa = std::max(0,x-1), xb = std::min(columns-1,x+1);
                const auto i = index(x,z);
                const auto n = glm::normalize(glm::vec3{(elevation(xa,z)-elevation(xb,z))/((xb-xa)*spacing_.x),
                    1.0F, (elevation(x,zb)-elevation(x,za))/((zb-za)*spacing_.y)});
                auto& v = vertices_[i];
                // Even X denotes an authored bed. Odd X packs a project tile's soil fraction.
                v.normal_x = static_cast<std::int16_t>(std::lround(n.x * 16383)*2);
                // Reserve the low five bits of the Z normal for compaction in the shared SNORM vertex layout.
                const int nz = std::clamp(static_cast<int>(std::lround(n.z * 1023)), -1023, 1022);
                const float packed = std::clamp((rest_heights_[i] - v.position[1]) / 0.13F, 0.0F, 1.0F);
                v.normal_z = static_cast<std::int16_t>(nz * 32 + std::lround(packed * 31));
            }
        }
    }
    SnowSurfaceSettings settings_{};
    bool tiled_ = false, tile_ready_ = false, wide_ = false, fine_center_ = false;
    glm::vec2 corner_{}, spacing_{1.0F};
    std::vector<float> rest_heights_;
    std::vector<TerrainVertex> vertices_;
    std::array<std::uint64_t, rows> row_revision_{};
    std::uint64_t revision_ = 0;
    Rect disturbed_{};
    float refill_pending_ = 0;
};
} // namespace nane
