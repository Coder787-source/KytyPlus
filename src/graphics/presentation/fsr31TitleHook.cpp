#include "graphics/presentation/fsr31TitleHook.h"
#include "graphics/host_gpu/renderer/cache/bufferCache.h"
#include "graphics/host_gpu/renderer/image/image.h"
#include "kernel/memory.h"
#include "loader/systemContent.h"
#include "common/emulatorConfig.h"
#include <nlohmann/json.hpp>
#include <array>
#include <algorithm>
#include <stdexcept>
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
uint64_t U64(const Json& v) {
    if (v.is_number_unsigned()) return v.get<uint64_t>();
    if (!v.is_string()) throw std::runtime_error("expected unsigned integer or hex string");
    const auto s = v.get<std::string>(); size_t n = 0;
    if (s.empty() || s.front() == '-') throw std::runtime_error("invalid number");
    auto value = std::stoull(s,&n,0);
    if (n != s.size()) throw std::runtime_error("invalid numeric suffix");
    return value;
}
uint32_t U32(const Json& v) { auto n=U64(v); if(n>UINT32_MAX) throw std::runtime_error("integer overflow"); return static_cast<uint32_t>(n); }
Key ReadKey(const Json& j) { auto k=Key{U64(j.at("shader")),U32(j.at("resource"))}; if(!k.first) throw std::runtime_error("zero shader hash"); return k; }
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
Format ParseFormat(const std::string& f) {
    if(f=="Rgba8")return Format::Rgba8;
    if(f=="R32Float")return Format::R32Float;
    if(f=="D32Float")return Format::D32Float;
    if(f=="Rg16Float")return Format::Rg16Float;
    if(f=="Rg32Float")return Format::Rg32Float;
    if(f=="R8Mask")return Format::R8Mask;
    throw std::runtime_error("unsupported image format");
}
ScalarRule ReadRule(const Json& j, bool allow_literal) {
    ScalarRule r;
    if (allow_literal && j.contains("verified_constant")) {
        r.literal=true; r.value=j.at("verified_constant").get<float>();
        if(!std::isfinite(r.value))throw std::runtime_error("invalid scalar");
    } else {
        r.key=ReadKey(j); r.offset=U64(j.at("offset"));
        if(r.offset%4 || r.offset>65532)throw std::runtime_error("invalid scalar offset");
    }
    return r;
}
bool Init() {
    if (state.initialized) return state.trace || state.valid;
    const char* trace=std::getenv("KYTY_FSR31_TRACE");
    const char* profile=std::getenv("KYTY_FSR31_TITLE_PROFILE");
    if ((!trace || !*trace) && (!profile || !*profile)) {state.initialized=true;return false;}
    if (!Loader::SystemContentParamSfoGetString("TITLE_ID",&state.title) ||
        !Loader::SystemContentParamSfoGetString("APP_VER",&state.version)) return false;
    state.initialized=true;
    // This hook is intentionally restricted to the title in issue #17.
    if(state.title!="PPSA01341")return false;
    if(trace && *trace) {
        state.log.open(trace,std::ios::out|std::ios::trunc);state.trace=bool(state.log);
        if (const char* shader=std::getenv("KYTY_FSR31_TRACE_SHADER")) {
            try { state.trace_shader=U64(Json(std::string(shader))); } catch(...) {}
        }
    }
    if(profile && *profile)try {
        std::ifstream f(profile); Json j; f>>j;
        if(j.at("title_id")!=state.title || j.at("app_ver")!=state.version ||
           j.at("schema")!=1 || j.at("verified")!=true) throw std::runtime_error("profile not verified for this title/build");
        state.width=U32(j.at("render_width"));state.height=U32(j.at("render_height"));
        if(!state.width||!state.height)throw std::runtime_error("invalid render dimensions");
        state.flags=(j.at("reverse_depth").get<bool>()?ReverseDepth:0u)|
                    (j.at("motion_contains_jitter").get<bool>()?MotionContainsJitter:0u);
        for(size_t i=0;i<Roles.size();++i) {
            const auto& images=j.at("images");
            if(!images.contains(Roles[i]) || images.at(Roles[i]).is_null()) {if(i<3)throw std::runtime_error("missing required image");continue;}
            const auto& r=images.at(Roles[i]);state.image_rules[i]={ReadKey(r),ParseFormat(r.at("format").get<std::string>()),true};
        }
        for(size_t i=0;i<Names.size();++i) {
            // Jitter and frame timing must be real per-frame values, never literal defaults.
            state.rules[i]=ReadRule(j.at("scalars").at(Names[i]),i!=0&&i!=1&&i!=4);
        }
        state.reset_rule=ReadRule(j.at("history_reset"),false);
        state.reset_mask=U32(j.at("history_reset").at("mask"));
        if(!state.reset_mask)throw std::runtime_error("reset mask is zero");
        state.valid=true;
    } catch(const std::exception& e) {
        if(state.trace)state.log<<Json{{"profile_error",e.what()}}.dump()<<'\n';
    }
    return state.trace||state.valid;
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
