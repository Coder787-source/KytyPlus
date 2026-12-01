#include "graphics/presentation/fsr31TitleHook.h"
#include "graphics/host_gpu/renderer/cache/bufferCache.h"
#include "graphics/host_gpu/renderer/image/image.h"
#include "kernel/memory.h"
#include "loader/systemContent.h"
#include "common/emulatorConfig.h"
#include <nlohmann/json.hpp>
#include <array>
#include <algorithm>
#include <cerrno>
#include <utility>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <map>
#include <string>
#include <tuple>
#include <vector>

namespace Libs::Graphics {
namespace {
using namespace KytyFsr31Guest;
using Json = nlohmann::json;
using Key = std::pair<uint64_t,uint32_t>;
constexpr size_t MaxBindings = 4096, MaxFrames = 240;
constexpr std::array<const char*,10> Names {"jitter_x","jitter_y","motion_scale_x","motion_scale_y",
    "frame_time_ms","pre_exposure","camera_near","camera_far","vertical_fov","meters_per_unit"};
constexpr std::array<const char*,6> Roles {"color","depth","motion","exposure","reactive","composition"};
struct ImageRecord { Resource resource; uint32_t width = 0, height = 0; bool ambiguous = false; };
struct ScalarRule { Key key; uint64_t offset = 0; bool literal = false; float value = 0; };
struct ImageRule { Key key; Format format = Format::None; bool set = false; };
struct State {
    bool initialized = false, valid = false, trace = false, overflow = false;
    std::string title, version;
    std::ofstream log;
    uint64_t frame = 0, trace_shader = 0;
    const CommandScheduler* scheduler = nullptr;
    std::map<Key,ImageRecord> images;
    std::map<Key,std::pair<uint64_t,uint64_t>> buffers;
    std::array<ScalarRule,10> rules;
    std::array<ImageRule,6> image_rules;
    std::array<std::optional<float>,10> values;
    std::array<bool,10> ambiguous {};
    std::optional<ScalarRule> reset_rule;
    std::optional<uint32_t> reset_value;
    bool reset_ambiguous = false;
    uint32_t reset_mask = 0, flags = 0;
    uint32_t width = 0, height = 0;
    std::map<Key,std::vector<uint32_t>> snapshots;
};
thread_local State state;
const Json* Find(const Json& j, const char* name) {
    if (!j.is_object()) return nullptr;
    const auto it = j.find(name);
    return it == j.end() ? nullptr : &*it;
}
bool U64(const Json& v, uint64_t& out) {
    if (v.is_number_unsigned()) { out = v.get<uint64_t>(); return true; }
    if (v.is_number_integer()) {
        const auto n = v.get<int64_t>();
        if (n < 0) return false;
        out = static_cast<uint64_t>(n);
        return true;
    }
    if (!v.is_string()) return false;
    const auto s = v.get<std::string>();
    if (s.empty() || s.front() == '-') return false;
    errno = 0;
    char* end = nullptr;
    const auto n = std::strtoull(s.c_str(), &end, 0);
    if (errno == ERANGE || end == s.c_str() || !end || *end != '\0') return false;
    out = static_cast<uint64_t>(n);
    return true;
}
bool U32(const Json& v, uint32_t& out) {
    uint64_t n = 0;
    if (!U64(v, n) || n > UINT32_MAX) return false;
    out = static_cast<uint32_t>(n);
    return true;
}
bool ReadKey(const Json& j, Key& out) {
    const auto* shader = Find(j, "shader");
    const auto* resource = Find(j, "resource");
    if (!shader || !resource) return false;
    Key key {};
    if (!U64(*shader, key.first) || !U32(*resource, key.second) || !key.first) return false;
    out = key;
    return true;
}
Format Native(vk::Format f) {
    switch (f) {
    case vk::Format::eR8G8B8A8Unorm: return Format::Rgba8;
    case vk::Format::eR32Sfloat: return Format::R32Float;
    case vk::Format::eD32Sfloat: return Format::D32Float;
    case vk::Format::eR16G16Sfloat: return Format::Rg16Float;
    case vk::Format::eR32G32Sfloat: return Format::Rg32Float;
    case vk::Format::eR8Unorm: return Format::R8Mask;
    default: return Format::None;
    }
}
bool ParseFormat(const std::string& f, Format& out) {
    if (f == "Rgba8") out = Format::Rgba8;
    else if (f == "R32Float") out = Format::R32Float;
    else if (f == "D32Float") out = Format::D32Float;
    else if (f == "Rg16Float") out = Format::Rg16Float;
    else if (f == "Rg32Float") out = Format::Rg32Float;
    else if (f == "R8Mask") out = Format::R8Mask;
    else return false;
    return true;
}
bool ReadRule(const Json& j, bool allow_literal, ScalarRule& out) {
    ScalarRule rule;
    const auto* constant = Find(j, "verified_constant");
    if (allow_literal && constant) {
        if (!constant->is_number()) return false;
        rule.literal = true;
        rule.value = constant->get<float>();
        if (!std::isfinite(rule.value)) return false;
    } else {
        const auto* offset = Find(j, "offset");
        if (!offset || !ReadKey(j, rule.key) || !U64(*offset, rule.offset) ||
            rule.offset % 4 || rule.offset > 65532) return false;
    }
    out = rule;
    return true;
}
bool ReadBool(const Json& j, const char* name, bool& out) {
    const auto* v = Find(j, name);
    if (!v || !v->is_boolean()) return false;
    out = v->get<bool>();
    return true;
}
bool ReadString(const Json& j, const char* name, std::string& out) {
    const auto* v = Find(j, name);
    if (!v || !v->is_string()) return false;
    out = v->get<std::string>();
    return true;
}
bool ReadNumber(const Json& j, const char* name, uint32_t& out) {
    const auto* v = Find(j, name);
    return v && U32(*v, out);
}
bool Init() {
    if (state.initialized) return state.trace || state.valid;
    const char* trace = std::getenv("KYTY_FSR31_TRACE");
    const char* profile = std::getenv("KYTY_FSR31_TITLE_PROFILE");
    if ((!trace || !*trace) && (!profile || !*profile)) {
        state.initialized = true;
        return false;
    }
    if (!Loader::SystemContentParamSfoGetString("TITLE_ID", &state.title) ||
        !Loader::SystemContentParamSfoGetString("APP_VER", &state.version)) return false;
    state.initialized = true;
    // This hook is intentionally restricted to the title in issue #17.
    if (state.title != "PPSA01341") return false;
    if (trace && *trace) {
        state.log.open(trace, std::ios::out | std::ios::trunc);
        state.trace = bool(state.log);
        if (const char* shader = std::getenv("KYTY_FSR31_TRACE_SHADER")) {
            uint64_t value = 0;
            if (U64(Json(std::string(shader)), value)) state.trace_shader = value;
        }
    }
    if (profile && *profile) {
        const auto log_profile_error = [&](const char* reason) {
            if (state.trace) state.log << Json{{"profile_error", reason}}.dump() << '\n';
        };
        std::ifstream f(profile);
        if (!f) {
            log_profile_error("cannot open title profile");
            return state.trace;
        }
        // Parse in non-throwing mode: this project builds with C++ exceptions disabled.
        const Json j = Json::parse(f, nullptr, false);
        if (j.is_discarded() || !j.is_object()) {
            log_profile_error("invalid profile JSON");
            return state.trace;
        }
        std::string title_id, app_ver;
        uint32_t schema = 0;
        bool verified = false;
        if (!ReadString(j, "title_id", title_id) || title_id != state.title ||
            !ReadString(j, "app_ver", app_ver) || app_ver != state.version ||
            !ReadNumber(j, "schema", schema) || schema != 1 ||
            !ReadBool(j, "verified", verified) || !verified) {
            log_profile_error("profile identity, schema, or verification flag mismatch");
            return state.trace;
        }
        if (!ReadNumber(j, "render_width", state.width) ||
            !ReadNumber(j, "render_height", state.height) ||
            !state.width || !state.height) {
            log_profile_error("invalid render dimensions");
            return state.trace;
        }
        bool reverse_depth = false, motion_contains_jitter = false;
        if (!ReadBool(j, "reverse_depth", reverse_depth) ||
            !ReadBool(j, "motion_contains_jitter", motion_contains_jitter)) {
            log_profile_error("invalid depth or motion-vector flags");
            return state.trace;
        }
        state.flags = (reverse_depth ? ReverseDepth : 0u) |
                      (motion_contains_jitter ? MotionContainsJitter : 0u);
        const auto* images = Find(j, "images");
        if (!images || !images->is_object()) {
            log_profile_error("missing image bindings");
            return state.trace;
        }
        for (size_t i = 0; i < Roles.size(); ++i) {
            const auto* r = Find(*images, Roles[i]);
            if (!r || r->is_null()) {
                if (i < 3) {
                    log_profile_error("missing required color, depth, or motion image");
                    return state.trace;
                }
                continue;
            }
            Key key {};
            std::string format_name;
            Format format = Format::None;
            if (!ReadKey(*r, key) || !ReadString(*r, "format", format_name) ||
                !ParseFormat(format_name, format)) {
                log_profile_error("invalid image binding");
                return state.trace;
            }
            state.image_rules[i] = {key, format, true};
        }
        const auto* scalars = Find(j, "scalars");
        if (!scalars || !scalars->is_object()) {
            log_profile_error("missing scalar bindings");
            return state.trace;
        }
        for (size_t i = 0; i < Names.size(); ++i) {
            const auto* value = Find(*scalars, Names[i]);
            // Jitter and frame timing must be real per-frame values, never literal defaults.
            if (!value || !ReadRule(*value, i != 0 && i != 1 && i != 4, state.rules[i])) {
                log_profile_error("invalid or missing scalar binding");
                return state.trace;
            }
        }
        const auto* history_reset = Find(j, "history_reset");
        ScalarRule reset_rule {};
        if (!history_reset || !ReadRule(*history_reset, false, reset_rule)) {
            log_profile_error("invalid history reset binding");
            return state.trace;
        }
        state.reset_rule = reset_rule;
        if (!ReadNumber(*history_reset, "mask", state.reset_mask) || !state.reset_mask) {
            state.reset_rule.reset();
            log_profile_error("invalid history reset mask");
            return state.trace;
        }
        state.valid = true;
    }
    return state.trace || state.valid;
}
bool Enter(CommandScheduler& scheduler) {
    if(!Init())return false;
    if(!state.scheduler)state.scheduler=&scheduler;
    if(state.scheduler!=&scheduler) {state.overflow=true;return false;}
    return state.valid||(state.trace&&state.frame<MaxFrames);
}
void ClearFrame() {
    state.images.clear();state.buffers.clear();state.snapshots.clear();
    state.values={};state.ambiguous={};state.reset_value.reset();state.reset_ambiguous=false;
    state.overflow=false;state.scheduler=nullptr;
}
} // namespace
void FsrTitleObserveImage(CommandScheduler& scheduler,uint64_t shader,uint32_t resource,const Image& image) {
    if(!Enter(scheduler))return;
    const Key key{shader,resource};
    const auto& b=image.backing;
    const auto format=Native(b.format);
    if(format==Format::None || !image.registered || image.depth_id || !b.image ||
       b.extent.depth!=1 || b.layers!=1 || b.mip_levels!=1 || b.samples!=1) return;
    if(!state.images.contains(key)&&state.images.size()>=MaxBindings){state.overflow=true;return;}
    ImageRecord rec{{image.info.data.address,image.info.data.size,format,0},b.extent.width,b.extent.height,false};
    auto [it,inserted]=state.images.try_emplace(key,rec);
    if(!inserted && (it->second.resource.address!=rec.resource.address || it->second.resource.bytes!=rec.resource.bytes ||
        it->second.resource.format!=rec.resource.format || it->second.width!=rec.width || it->second.height!=rec.height))it->second.ambiguous=true;
}
void FsrTitleObserveBuffer(CommandScheduler& scheduler,BufferCache& cache,uint64_t shader,uint32_t resource,
                           uint64_t address,uint64_t bytes,bool written) {
    if(!Enter(scheduler)||written||!address||!bytes)return;
    const Key key{shader,resource};
    if(state.trace&&state.frame<MaxFrames) {
        if(!state.buffers.contains(key)&&state.buffers.size()>=MaxBindings){state.overflow=true;return;}
        auto [it,inserted]=state.buffers.try_emplace(key,std::pair{address,bytes});
        if(!inserted&&it->second!=std::pair{address,bytes})it->second={0,0};
        if(shader==state.trace_shader&&!state.snapshots.contains(key)) {
            const auto size=static_cast<size_t>(std::min<uint64_t>(bytes,256)&~uint64_t{3});
            std::vector<uint32_t> data(size/4);
            if(size&&!cache.HasGpuDirtyBytes(address,size)&&LibKernel::Memory::TryReadBacking(address,data.data(),size))state.snapshots.emplace(key,std::move(data));
        }
    }
    if(!state.valid)return;
    auto read=[&](const ScalarRule& r,void* dest) {
        return r.key==key && r.offset<=bytes && bytes-r.offset>=4 && address<=UINT64_MAX-r.offset &&
            !cache.HasGpuDirtyBytes(address+r.offset,4) && LibKernel::Memory::TryReadBacking(address+r.offset,dest,4);
    };
    for(size_t i=0;i<state.rules.size();++i) {
        const auto& r=state.rules[i];float v=0;
        if(r.literal||r.key!=key)continue;
        if(!read(r,&v)||!std::isfinite(v)){state.ambiguous[i]=true;continue;}
        if(state.values[i]&&*state.values[i]!=v)state.ambiguous[i]=true;
        state.values[i]=v;
    }
    if(state.reset_rule&&state.reset_rule->key==key){uint32_t v=0;if(!read(*state.reset_rule,&v))state.reset_ambiguous=true;
        else {if(state.reset_value&&*state.reset_value!=v)state.reset_ambiguous=true;state.reset_value=v;}}
}
std::optional<Mailbox> FsrTitleTakeFrame(CommandScheduler& scheduler,const ImageInfo& video) {
    if(!Enter(scheduler)){if(state.scheduler)ClearFrame();return std::nullopt;}
    ++state.frame;
    if(state.trace&&state.frame<=MaxFrames) {
        Json j={{"title_id",state.title},{"app_ver",state.version},{"frame",state.frame},{"video_out",video.data.address},{"overflow",state.overflow}};
        j["images"]=Json::array();j["buffers"]=Json::array();
        for(const auto& [k,v]:state.images)j["images"].push_back({{"shader",k.first},{"resource",k.second},{"address",v.resource.address},{"bytes",v.resource.bytes},{"format",static_cast<uint32_t>(v.resource.format)},{"width",v.width},{"height",v.height},{"ambiguous",v.ambiguous}});
        for(const auto& [k,v]:state.buffers){Json b={{"shader",k.first},{"resource",k.second},{"address",v.first},{"bytes",v.second}};if(auto it=state.snapshots.find(k);it!=state.snapshots.end()&&v.first)b["words"]=it->second;j["buffers"].push_back(std::move(b));}
        state.log<<j.dump()<<'\n'; if(state.frame==MaxFrames)state.log.flush();
    }
    Mailbox m {}; bool ok=state.valid&&!state.overflow&&state.reset_value&&!state.reset_ambiguous;
    m.begin=m.end=state.frame*2;m.video_out_address=video.data.address;
    m.render_width=state.width;m.render_height=state.height;
    m.output_width=Config::GetFsrOutputWidth();m.output_height=Config::GetFsrOutputHeight();
    if(!m.output_width)m.output_width=video.extent.width;if(!m.output_height)m.output_height=video.extent.height;
    m.flags=state.flags;if(state.reset_value&&(*state.reset_value&state.reset_mask))m.flags|=ResetHistory;
    std::array<Resource*,6> dest{&m.color,&m.depth,&m.motion,&m.exposure,&m.reactive,&m.composition};
    if(ok)for(size_t i=0;i<dest.size();++i){const auto& r=state.image_rules[i];if(!r.set)continue;
        const auto it=state.images.find(r.key);if(it==state.images.end()||it->second.ambiguous||it->second.resource.format!=r.format||
            it->second.width!=(i==3?1:state.width)||it->second.height!=(i==3?1:state.height)){ok=false;break;}
        *dest[i]=it->second.resource;
        if(i==3){if(r.format==Format::Rg16Float)dest[i]->format=Format::Rg16Exposure;else if(r.format==Format::Rg32Float)dest[i]->format=Format::Rg32Exposure;else ok=false;}
    }
    std::array<float*,10> scalars{&m.jitter_x,&m.jitter_y,&m.motion_scale_x,&m.motion_scale_y,&m.frame_time_ms,&m.pre_exposure,&m.camera_near,&m.camera_far,&m.vertical_fov,&m.meters_per_unit};
    if(ok)for(size_t i=0;i<scalars.size();++i){if(state.rules[i].literal)*scalars[i]=state.rules[i].value;
        else if(!state.ambiguous[i]&&state.values[i])*scalars[i]=*state.values[i];else{ok=false;break;}}
    ClearFrame();return ok?std::optional<Mailbox>{m}:std::nullopt;
}
} // namespace Libs::Graphics
