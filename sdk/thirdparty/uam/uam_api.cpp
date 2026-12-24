// uam_api.h on top of uam's DekoCompiler (one thread only, see the header)
#include "uam_api.h"

#include "compiler_iface.h"
#include "uam_log.h"

namespace nv50_ir {
extern bool gUamSinPostRADualIssue;  // fc3-switch DIAGNOSTIC T2, nv50_ir_peephole.cpp
}

namespace uam {
namespace {

void append_log(const char* msg, void* user) {
    static_cast<std::string*>(user)->append(msg);
}

pipeline_stage to_pipeline_stage(Stage s) {
    switch (s) {
        case Stage::Vertex: return pipeline_stage_vertex;
        case Stage::TessCtrl: return pipeline_stage_tess_ctrl;
        case Stage::TessEval: return pipeline_stage_tess_eval;
        case Stage::Geometry: return pipeline_stage_geometry;
        case Stage::Fragment: return pipeline_stage_fragment;
        case Stage::Compute: return pipeline_stage_compute;
    }
    return pipeline_stage_fragment;
}

bool g_resident = false;

}  // namespace

void init(bool resident_frontend) {
    glsl_frontend_init();
    g_resident = resident_frontend;
    DekoCompiler::SetFrontendResident(resident_frontend);
}

void shutdown() {
    if (g_resident) glsl_frontend_exit();
    g_resident = false;
    DekoCompiler::SetFrontendResident(false);
}

Result compile(Stage stage, const char* glsl) { return compile(stage, glsl, false); }

Result compile(Stage stage, const char* glsl, bool sin_postra_dual_issue) {
    Result r;
    nv50_ir::gUamSinPostRADualIssue = sin_postra_dual_issue;  // DIAGNOSTIC T2; one compile worker, not reentrant
    uam_set_log_callback(append_log, &r.log);
    {
        DekoCompiler c(to_pipeline_stage(stage), 3);
        r.ok = glsl && c.CompileGlsl(glsl);
        if (r.ok) c.WriteDksh(r.dksh);
    }
    nv50_ir::gUamSinPostRADualIssue = false;
    uam_set_log_callback(nullptr, nullptr);
    return r;
}

}  // namespace uam
