"""Compile the production projection functions in a small engine-free harness.

Run from a VS x64 developer prompt: python tools/tests/flexfov_math.py
An optional --generate-only writes the translation unit for other compilers.
"""
from pathlib import Path
import subprocess
import sys

root = Path(__file__).resolve().parents[2]
source = (root / 'Amalgam/src/Features/Visuals/FlexFOV/FlexFOV.cpp').read_text()


def definition(marker):
    start = source.index(marker)
    brace = source.index('{', start)
    depth = 1
    end = brace + 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end]


prefix = r'''
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <vector>
#include <cassert>
#include <cstring>
struct Vec3 {
    float x=0,y=0,z=0;
    Vec3() = default;
    Vec3(float a,float b,float c):x(a),y(b),z(c){}
    Vec3 operator+(const Vec3& b) const {return {x+b.x,y+b.y,z+b.z};}
    Vec3 operator-(const Vec3& b) const {return {x-b.x,y-b.y,z-b.z};}
    Vec3 operator*(float b) const {return {x*b,y*b,z*b};}
    float Dot(const Vec3& b) const {return x*b.x+y*b.y+z*b.z;}
    Vec3 Cross(const Vec3& b) const {return {y*b.z-z*b.y,z*b.x-x*b.z,x*b.y-y*b.x};}
    Vec3 Normalized() const {float n=std::sqrt(Dot(*this));return *this*(1.f/(1.1920929e-7f+n));}
};

// Projection is compiled directly from the same header as the renderer.
@INCLUDE@
using namespace FlexProjection;
'''.replace('@INCLUDE@', (root / 'Amalgam/src/Features/Visuals/FlexFOV/FlexProjection.h').read_text().replace('#pragma once', ''))
prefix += (root / 'Amalgam/src/Features/Visuals/FlexFOV/FlexMesh.h').read_text().replace('#pragma once','')
markers = [
    'static bool RayCovered', 'static bool MustRefresh', 'struct RefreshCandidate',
    'static void SchedulePeripheral', 'static double RetryDelay',
]
body = '\n'.join(definition(m) + (';' if m.startswith('struct ') else '') for m in markers)
# Exercise the production planner with only its engine/config inputs stubbed.
planner_prefix = r'''
namespace Vars::Visuals::UI {
    template<class T> struct Var {T Value;};
    struct Range {float Min,Max;};
    Var<float> FieldOfView{140},FlexFOVStrength{1};
    Var<bool> FlexFOVStereographic{false},FlexFOVVertStereo{false},FlexFOVStaggerFront{false};
    Var<Range> FlexFOVTransition{{160,300}};
}
static constexpr float FLEXFOV_FACE_FOV=130, FLEXFOV_WIDE_FOV_V=145;
static constexpr float FLEXFOV_TIGHT_MARGIN_DEG=8, FLEXFOV_TIGHT_QUANT_DEG=4;
constexpr int MATERIAL_SINGLE_THREADED=0,MATERIAL_RT_DEPTH_NONE=2,MATERIAL_TRIANGLES=0;
constexpr int MATERIAL_MODEL=0,MATERIAL_VIEW=1,MATERIAL_PROJECTION=2;
struct MeshDesc_t {
    float *m_pPosition,*m_pTexCoord[1]; unsigned short* m_pIndices; unsigned char* m_pColor;
    int m_nFirstVertex,m_VertexSize_Color,m_VertexSize_Position,m_VertexSize_TexCoord[1];
};
struct IMesh {
    float pos[9],uv[6]; unsigned short indices[3];
    void SetPrimitiveType(int){}
    void LockMesh(int nv,int ni,MeshDesc_t& desc){
        assert(nv==3&&ni==3);
        desc.m_pPosition=pos; desc.m_pTexCoord[0]=uv; desc.m_pIndices=indices;
        desc.m_VertexSize_Position=12; desc.m_VertexSize_TexCoord[0]=8;
    }
    void UnlockMesh(int,int,MeshDesc_t&){}
    void Draw(){}
};
struct CViewSetup {int x=0,y=0,width=1920,height=1080;};
namespace H {struct {int m_nScreenW=1920,m_nScreenH=1080;} Draw;}
struct ITexture { int w,h;
    void DecrementReferenceCount(){}
    void DeleteIfUnreferenced(){delete this;}
     bool IsError(){return false;} bool IsRenderTarget(){return true;} void IncrementReferenceCount() {} int GetActualWidth(){return w;} int GetActualHeight(){return h;} };
struct IMaterial {int GetVertexFormat(){return 0;}};
bool IsErrorMaterial(IMaterial* m){return !m;}
struct KeyValues { KeyValues(const char*){} void SetString(const char*,const char*){} void SetInt(const char*,int){} };
namespace SDK { double now=1.0; double PlatFloatTime(){return now;} }
namespace I {
    struct Engine {bool IsInGame(){return true;}} engine;
    auto* EngineClient=&engine;
    struct MaterialSystemType {
        bool queued=false,missing=false,locked=false;
        int drains=0,flushes=0,blits=0,depth=0,matrices=0,width=1920,capacity=6,available=2;
        int GetThreadMode(){return 1;}
        void ExecuteQueued(){++drains;}
        int Lock(){assert(!locked);locked=true;return 1;}
        void Unlock(int){assert(locked);locked=false;}
        bool GetCallQueue(){return queued;}
        void Flush(bool){assert(locked&&!queued);++flushes;}
        void GetViewport(int& x,int& y,int& w,int& h){x=y=0;w=width;h=1080;}
        void GetWindowSize(int& w,int& h){w=width;h=1080;}
        int GetMaxVerticesToRender(IMaterial*){return capacity;}
        int GetMaxIndicesToRender(){return capacity;}
        void DrawScreenSpaceRectangle(IMaterial*,int,int,int,int,float,float,float,float,int,int,void*,int,int){
            assert(!depth&&!matrices);++blits;
        }
        ITexture* target=nullptr;
        bool failBind=false;
        ITexture* GetRenderTarget(){return target;}
        void PushRenderTargetAndViewport(ITexture* tex,int,int,int,int){++depth;target=failBind?nullptr:tex;}
        void PopRenderTargetAndViewport(){--depth;target=nullptr;}
        void MatrixMode(int){}
        void PushMatrix(){++matrices;}
        void PopMatrix(){--matrices;}
        void LoadIdentity(){}
        void Bind(IMaterial*){}
        IMesh mesh;
        IMesh* CreateStaticMesh(int,const char*,IMaterial*){return nullptr;}
        IMesh* GetDynamicMesh(bool,void*,void*,IMaterial*){assert(depth==1);return available-->0?&mesh:nullptr;}
        int destroyed=0;
        MaterialSystemType* GetRenderContext(){return missing?nullptr:this;}
        void DestroyStaticMesh(IMesh* mesh){++destroyed;delete mesh;}
        void Release(){}
        bool failBack=false; int calls=0,brackets=0;
        void BeginRenderTargetAllocation(){++brackets;}
        void EndRenderTargetAllocation(){--brackets;}
        ITexture* CreateNamedRenderTargetTextureEx(const char* name,int w,int h,int,int,int,int,int) {
            ++calls;
            if(failBack && std::strstr(name,"Back")) return nullptr;
            return new ITexture{w,h};
        }
    } materialSystem;
    auto* MaterialSystem=&materialSystem;
}
namespace F {
struct GlowType {void UnloadFlexBuffers(){}} Glow;
struct MaterialsType { void Remove(IMaterial* m){delete m;} IMaterial* Create(const char*,KeyValues* kv){delete kv; return new IMaterial;} } Materials; }
constexpr int RT_SIZE_LITERAL=0,IMAGE_FORMAT_RGB888=0,MATERIAL_RT_DEPTH_SEPARATE=0;
constexpr int TEXTUREFLAGS_CLAMPS=1,TEXTUREFLAGS_CLAMPT=2,CREATERENDERTARGETFLAGS_HDR=4,CREATERENDERTARGETFLAGS_AUTOMIPMAP=8;
struct CFlexFOV {
    struct FaceFrustum {Vec3 m_vFwd,m_vRight,m_vUp;float m_flTanX=0,m_flTanY=0;};
    enum {FACE_FRONT,FACE_BACK,FACE_LEFT,FACE_RIGHT,FACE_UP,FACE_DOWN,FACE_COUNT};
    bool m_bWideRig=true,m_bWantDirty=true,m_bPlanStaggerFront=false,m_bPlanValid=false;
	FlexProjection::FaceMesh m_mesh[FACE_COUNT];
	std::vector<int> m_vertexMap[FACE_COUNT];
	std::vector<unsigned char> m_mask;
    RayCtx m_tLens; InverseLut m_tLensLut; float m_displayFov=0;
    Vec3 m_vViewAngles;
    float m_flFovX=0,m_flStrength=0,m_flStereoBlend=0,m_flAspect=0,m_flTierLo=0,m_flTierHi=0;
    float m_flFaceShare[6]={};
    float m_flWantX0[6]={},m_flWantX1[6]={},m_flWantY0[6]={},m_flWantY1[6]={};
    float m_flNeedX0[6]={},m_flNeedX1[6]={},m_flNeedY0[6]={},m_flNeedY1[6]={};
    bool m_bWantValid[6]={},m_bFaceNeeded[6]={};
    unsigned m_uPlanGen=0;
    std::vector<Vec3> m_vPlanRays;
    bool PrepareProjection(float);
    bool m_bComposite=true,m_bMipmaps=false;
    double m_flNextAllocation=0;
    int m_targetW[6]={},m_targetH[6]={}; float m_flFaceCostMs[6]={}; void RetireCompMeshes(int face=-1);
    struct RetiredMesh {IMesh* m_pMesh; unsigned m_uFrame;};
    struct RetiredFace {IMaterial* m_pMaterial; ITexture* m_pTexture; unsigned m_uFrame; size_t m_uBytes=0;};
    struct RetireStats {unsigned attempts=0,drained=0,deferred=0,fallback=0,streak=0,destroyedMeshes=0,releasedTextures=0,releasedMaterials=0;} m_retireStats;
    static constexpr unsigned RETIRE_SAFE_AGE=8,RETIRE_FALLBACK_AGE=16,RETIRE_FALLBACK_STREAK=4;
    unsigned m_allocFailures=0,m_stageFailures=0;
    enum {FB_NONE,FB_NOT_IN_GAME,FB_VIEW,FB_ZOOM,FB_DEBOUNCE,FB_PLAN,FB_ALLOC,FB_CAPTURE,FB_MESH,FB_STAGE,FB_VIEWPORT,FB_PAINT};
    int m_eFallback=FB_NONE; void Fallback(int e){if(m_eFallback==FB_NONE)m_eFallback=e;}
    std::vector<RetiredFace> m_vRetired;
    std::vector<RetiredMesh> m_vRetiredMeshes;
    IMesh* m_pCompMesh[6]={};
    unsigned m_retireTick=0,m_stableFrames[6]={};
    bool m_bFrameReady=false,m_bPaintedComposite=false;
    bool m_staged=false,m_replacePending=false,m_bDrawing=false,cheap=false;
    int m_meshW=1920,m_meshH=1080,m_nCompChunks=0,COMP_BAKE_STABLE_FRAMES=3;
    double m_nextStage=0,m_nextBake=0,m_flCompositeMs=0;
    IMaterial* m_stageMaterial=nullptr; ITexture* m_stageTexture=nullptr;
    bool EnsureStage(); bool PresentStage(); void StageComposite(); void DrawComposite();
    bool ShouldReplaceView(){return m_staged;}
    void BeginCheapMainView(){cheap=true;}
    bool TryReplaceScene(const CViewSetup&);
    void DrainRetired(bool);
    void RetireFaces();
    void Unload(bool);
    int m_iFaceW=512,m_iFaceH=512;
    ITexture* m_pFaceTextures[6]={}; IMaterial* m_pFaceMaterials[6]={};
    bool m_bFaceCapValid[6]={};
    void RetireResource(IMaterial*,ITexture*);
    bool EnsureFaces();
};
'''
planner_body = '\n'.join(definition(m) for m in [
    'static float CurrentFov', 'static float WideYawDeg', 'static void TransitionBand',
    'static float CurrentStereoBlend', 'static float MaxStereoBlend', 'static bool UseWideRig',
])
planner_body += '\n' + '\n'.join(line for line in source.splitlines() if line.startswith('static const Vec3 s_Face'))
planner_body += '\n' + definition('static int CanonicalRigBases')
planner_body += '\n' + definition('static CFlexFOV::FaceFrustum FrustumFromRect')
planner_body += '\n' + definition('bool CFlexFOV::PrepareProjection')
planner_body += '\n' + definition('static const char* s_szFaceNames') + ';'
planner_body += '\n' + definition('bool CFlexFOV::EnsureFaces')
for member in ('EnsureStage','PresentStage','TryReplaceScene'):
    planner_body += '\n' + definition('bool CFlexFOV::'+member+'(')
for member in ('StageComposite','DrawComposite','RetireResource','RetireFaces','RetireCompMeshes','DrainRetired','Unload'):
    planner_body += '\n' + definition('void CFlexFOV::'+member+'(')
tests = r'''
void regressions() {
    CFlexFOV planner;
    Vars::Visuals::UI::FieldOfView.Value=110;
    assert(planner.PrepareProjection(16.f/9.f));
    assert(planner.m_bFaceNeeded[0] && !planner.m_bFaceNeeded[1]);
    // A target-size rebuild invalidates resources, but demand is recomputed
    // without consulting any capture or GPU resource state.
    planner.m_bWantDirty=true;
    assert(planner.PrepareProjection(16.f/9.f));
    Vars::Visuals::UI::FieldOfView.Value=140;
    assert(planner.PrepareProjection(16.f/9.f));
    assert(planner.m_bFaceNeeded[0] && planner.m_bFaceNeeded[1]);
    I::materialSystem.failBack=true;
    assert(!planner.EnsureFaces() && planner.m_allocFailures==1);
    auto* front=planner.m_pFaceTextures[0];
    assert(front && planner.m_pFaceMaterials[0] && !planner.m_pFaceTextures[1]);
    int calls=I::materialSystem.calls;
    assert(!planner.EnsureFaces() && calls==I::materialSystem.calls); // throttled retry
    SDK::now+=0.5; I::materialSystem.failBack=false;
    assert(planner.EnsureFaces() && planner.m_allocFailures==0 && planner.m_flNextAllocation==0);
    assert(front==planner.m_pFaceTextures[0]); // healthy targets survive a partial failure
    assert(planner.m_pFaceTextures[1] && !planner.m_bFaceCapValid[1]);
    assert(!planner.m_pFaceTextures[2] && I::materialSystem.brackets==0); // lazy allocation
    auto generation=planner.m_uPlanGen;
    assert(planner.PrepareProjection(16.f/9.f) && generation==planner.m_uPlanGen);
    planner.m_bWideRig=false; planner.m_bWantDirty=true;
    Vars::Visuals::UI::FieldOfView.Value=320;
    assert(planner.PrepareProjection(16.f/9.f));
    float share=0;
    for(int i=0;i<6;++i) share+=planner.m_flFaceShare[i];
    assert(std::fabs(share-1.f)<0.001f);

    // Reload drops published state immediately, while retaining the GPU objects.
    planner.m_bFrameReady=planner.m_bPaintedComposite=true;
    planner.m_pCompMesh[0]=new IMesh;
    planner.Unload(false);
    assert(!planner.m_bFrameReady&&!planner.m_bPaintedComposite);
    assert(planner.m_vRetired.size()==2&&planner.m_vRetiredMeshes.size()==1);
    planner.m_retireTick=7; planner.DrainRetired(false);
    assert(planner.m_vRetired.size()==2&&!I::materialSystem.destroyed);
    auto& renderer=I::materialSystem;
    planner.m_retireTick=80;
    renderer.queued=true;
    planner.DrainRetired(false);
    assert(!renderer.locked&&!renderer.destroyed&&!renderer.flushes&&renderer.drains==1);
    renderer.queued=false;
    renderer.missing=true;
    planner.DrainRetired(false);
    assert(!renderer.locked&&!renderer.destroyed&&planner.m_vRetired.size()==2);
    renderer.missing=false;
    planner.DrainRetired(false);
    assert(renderer.flushes==1&&!renderer.locked);
    assert(planner.m_vRetired.empty()&&I::materialSystem.destroyed==1);
    planner.m_pCompMesh[0]=new IMesh;
    planner.Unload(true);
    assert(planner.m_vRetiredMeshes.empty()&&I::materialSystem.destroyed==2);

    // Allocation retries back off exponentially, capped at 8 s.
    assert(RetryDelay(1)==0.4&&RetryDelay(2)==0.8&&RetryDelay(5)==6.4&&RetryDelay(6)==8.0&&RetryDelay(40)==8.0);

    // A queue that never clears: after a streak of deferred drains, aged
    // textures/materials are released on the main thread; meshes wait for a
    // locked, unqueued context.
    {
        CFlexFOV stuck;
        stuck.RetireResource(new IMaterial,new ITexture{64,64});
        stuck.m_vRetiredMeshes.push_back({new IMesh,0});
        assert(stuck.m_vRetired.front().m_uBytes==64*64*4);
        const int destroyed=renderer.destroyed;
        renderer.queued=true;
        stuck.m_retireTick=10; // due, but younger than the fallback age
        for(int i=0;i<4;++i) stuck.DrainRetired(false);
        const auto& st=stuck.m_retireStats;
        assert(st.attempts==4&&st.deferred==4&&st.streak==4&&!st.fallback&&stuck.m_vRetired.size()==1);
        stuck.m_retireTick=16;
        stuck.DrainRetired(false);
        assert(stuck.m_vRetired.empty()&&st.fallback==1&&st.releasedTextures==1&&st.releasedMaterials==1);
        assert(stuck.m_vRetiredMeshes.size()==1&&renderer.destroyed==destroyed&&!renderer.locked);
        renderer.queued=false;
        stuck.DrainRetired(false);
        assert(stuck.m_vRetiredMeshes.empty()&&renderer.destroyed==destroyed+1&&!st.streak&&st.drained==1&&st.destroyedMeshes==1);
        // Final shutdown under a queue releases every texture/material at once.
        renderer.queued=true;
        stuck.RetireResource(new IMaterial,new ITexture{8,8});
        stuck.DrainRetired(true);
        assert(stuck.m_vRetired.empty()&&st.releasedTextures==2);
        renderer.queued=false;
    }

    CFlexFOV display;
    display.m_bFrameReady=true;
    for(int i=0;i<2;++i){
        display.m_pFaceMaterials[i]=new IMaterial;
        display.m_mesh[i].vertices.resize(3);
        display.m_mesh[i].indices={0,1,2};
    }
    renderer.failBind=true;
    display.StageComposite();
    assert(!renderer.depth&&!display.m_staged&&renderer.available==2);
    renderer.failBind=false;
    renderer.available=1;
    display.StageComposite();
    display.DrawComposite();
    assert(!display.m_staged&&!display.m_bPaintedComposite&&!renderer.blits&&!renderer.depth&&!renderer.matrices);
    renderer.capacity=2;
    display.StageComposite();
    assert(!display.m_staged);
    renderer.capacity=6;
    renderer.available=2;
    display.StageComposite();
    assert(display.m_staged&&!display.m_bPaintedComposite);
    renderer.width=1280;
    display.m_replacePending=true;
    assert(!display.TryReplaceScene({})&&!display.cheap&&!renderer.blits);
    { CFlexFOV probe; probe.m_replacePending=true; CViewSetup small; small.width=1280;
      assert(!probe.TryReplaceScene(small)&&probe.m_eFallback==CFlexFOV::FB_VIEWPORT&&!probe.m_staged); }
    renderer.width=1920;
    display.DrawComposite();
    assert(!renderer.blits);
    renderer.available=2;
    display.StageComposite();
    display.m_replacePending=true;
    assert(display.TryReplaceScene({})&&display.cheap&&renderer.blits==1);
    assert(!display.TryReplaceScene({}));
    display.Unload(false);
    display.DrawComposite();
    assert(!display.m_staged&&!display.m_bPaintedComposite&&renderer.blits==1);
    display.Unload(true);
    assert(!renderer.brackets&&!renderer.depth&&!renderer.matrices);
    std::printf("Delayed retirement and staged presentation regressions passed\n");

    const Vec3 f(0,0,-1),r(1,0,0),u(0,1,0);
    assert(RayCovered({0.9f,0,-1},f,r,u,1,1));
    // Same local frustum, camera rotation moved the needed ray outside it.
    assert(!RayCovered({1.1f,0,-1},f,r,u,1,1));
    assert(!RayCovered({0,0,1},f,r,u,1,1));
    assert(MustRefresh(false,false,0,8,0,0));
    assert(MustRefresh(true,true,1,8,1,0));
    assert(MustRefresh(true,false,1,8,101,0));
    assert(MustRefresh(true,false,1,8,1,1024));
    assert(!MustRefresh(true,false,1,8,1,0));
    RefreshCandidate faces[4]; bool capture[4] = {};
    for(int i=1;i<4;++i) { faces[i].needed=true;faces[i].age=4;faces[i].ageMs=40;faces[i].share=0.2f;faces[i].costMs=1; }
    faces[1].forced=true;
    SchedulePeripheral(faces,4,1,1,0,capture);
    assert(capture[1] && !capture[2] && !capture[3]);
    faces[2].forced=true;
    SchedulePeripheral(faces,4,1,1,0.1f,capture);
    assert(capture[1] && capture[2] && !capture[3]); // mandatory work overrides both budgets
    faces[1].forced=faces[2].forced=false;
    faces[2].costMs=0.25f;
    SchedulePeripheral(faces,4,2,1,0.5f,capture);
    assert(!capture[1] && capture[2] && !capture[3]);
    faces[2].age=0;
    SchedulePeripheral(faces,4,2,1,0.5f,capture);
    assert(!capture[1] && !capture[2] && !capture[3]);
    SchedulePeripheral(faces,4,0,8,0.1f,capture);
    assert(capture[1] && capture[2] && capture[3]); // disabled staggering ignores optional limits

    for(int grid: {64,96}) {
        std::vector<FVert> vertices;
        std::vector<unsigned short> indices;
        for(int i=0;i<(grid+1)*(grid+1);++i) vertices.push_back({float(i),0,0,0,0});
        for(int y=0;y<grid;++y) for(int x=0;x<grid;++x) {
            int a=y*(grid+1)+x,b=a+grid+1;
            for(int v: {a,b,b+1,a,b+1,a+1}) indices.push_back((unsigned short)v);
        }
        assert(vertices.size()*5 < indices.size());
        for(int maxVertices: {3,17,4096,65535}) for(int maxIndices: {3,21,32768,65535}) {
            size_t base=0;
            std::vector<FVert> cv; std::vector<unsigned short> ci; std::vector<int> remap;
            while(base<indices.size()) {
                size_t start=base;
                BuildMeshChunk(vertices,indices,base,maxVertices,maxIndices,cv,ci,remap);
                assert(base>start && ci.size()%3==0);
                assert(cv.size()<=size_t(maxVertices) && ci.size()<=size_t(maxIndices));
                for(size_t i=0;i<ci.size();++i) {
                    assert(ci[i]<cv.size());
                    assert(cv[ci[i]].x==vertices[indices[start+i]].x);
                }
            }
        }
    }
    std::puts("Planning, allocation-failure, coverage, scheduling and indexed chunk regressions passed");
}
void sweep() {
    using namespace Vars::Visuals::UI;
    CFlexFOV plan;
    int plans=0, rays=0;
    for(float aspect: {4.f/3,16.f/9,21.f/9})
    for(int mode: {0,1,2})
    for(float d: {0.f,.5f,1.f,1.5f,2.f})
    for(float fov=90; fov<=360; fov+=2.5f) {
        FieldOfView.Value=fov; FlexFOVStrength.Value=d;
        FlexFOVStereographic.Value=mode==1; FlexFOVVertStereo.Value=mode==2;
        plan.m_vViewAngles.x=60;
        const bool wide=UseWideRig(fov,aspect);
        plan.m_bWantDirty=wide!=plan.m_bWideRig; plan.m_bWideRig=wide;
        assert(plan.PrepareProjection(aspect));
        ++plans;
        const auto& c=plan.m_tLens;
        Vec3 forward[6],right[6],up[6]; float hw,hh;
        int count=CanonicalRigBases(wide,fov,forward,right,up,hw,hh);
        int faces=0,indices=0;
        for(int i=0;i<count;++i) {
            auto& mesh=plan.m_mesh[i];
            if(mesh.indices.empty()) continue;
            ++faces;
            indices+=int(mesh.indices.size());
            auto fr=FrustumFromRect(forward[i],right[i],up[i],plan.m_flWantX0[i],plan.m_flWantX1[i],
                plan.m_flWantY0[i],plan.m_flWantY1[i]);
            bool changed=false;
            auto update=[&](){
                return mesh.Update(plan.m_vPlanRays,fr.m_vFwd,fr.m_vRight*(1.f/fr.m_flTanX),
                    fr.m_vUp*(1.f/fr.m_flTanY),changed);
            };
            assert(update());
            changed=false;
            assert(update()&&!changed);
            for(auto idx:mesh.indices) assert(idx<mesh.vertices.size());
        }
        const int n=fov>250?96:64;
        assert(indices==6*n*n);
        if(mode==0&&aspect==16.f/9&&d==1){
            if(fov==240||fov==245||fov==250) std::printf("%.0f degrees: %d faces\n",fov,faces);
            if(fov==240) assert(faces==2);
            if(fov==245||fov==250) assert(faces==3);
        }
        if(mode==0&&fov==160&&d>1){
            float sx=0,sy=0;
            assert(!ForwardProject({0,0,-1},c,sx,sy));
        }
        for(int i=0;i<=12;i++) for(int j=0;j<=8;j++){
            float x=i/12.f,y=j/8.f/aspect;
            auto v=ScreenToRay(x,y,c);
            assert(v.x>=-0.000001f);
            float sx=0,sy=0;
            assert(ForwardProject({v.x,v.y,-v.z},c,sx,sy));
            if(fov==360&&x==1&&mode!=1) sx=std::fabs(sx); // same meridian
            assert(std::max(std::fabs(sx-x),std::fabs(sy-y))*960.f<=0.25f);
            ++rays;
        }
    }
    plan.m_bWideRig=false; plan.m_bWantDirty=true;
    FlexFOVVertStereo.Value=false; FlexFOVStrength.Value=1;
    FieldOfView.Value=255;
    assert(plan.PrepareProjection(16.f/9)&&plan.EnsureFaces());
    assert(plan.m_targetW[4]==256&&plan.m_targetW[0]==512);
    FieldOfView.Value=320;
    assert(plan.PrepareProjection(16.f/9)&&plan.EnsureFaces());
    assert(plan.m_targetW[4]==512);
    FieldOfView.Value=255;
    assert(plan.PrepareProjection(16.f/9)&&plan.EnsureFaces()&&plan.m_targetW[4]==512);
    plan.Unload(true);
    assert(!plan.PrepareProjection(0));
    std::printf("%d production plans and tight meshes, %d lens checks passed\n",plans,rays);
}
int lensDomains() {
    using namespace Vars::Visuals::UI;
    const auto seam=MakeRayCtx(360,1,0,160,300);
    for(float side: {-1.f,1.f}) {
        auto ray=ScreenToRay(side,.25f,seam);
        assert(ray.x==0);
        float u,v;
        assert(ForwardProject({std::copysign(0.f,side),ray.y,-ray.z},seam,u,v));
        assert(std::fabs(u-1)<1e-6f && std::fabs(v-.25f)<1e-6f);
    }
    int failures=0, checks=0;
    for(float aspect: {9.f/16,4.f/3,16.f/9,21.f/9})
    for(float lo: {90.f,160.f,175.f})
    for(float hi: {lo,300.f,340.f})
    for(float fov: {90.f,140.f,160.f,175.f,180.f,200.f,240.f,250.f,300.f,335.f,360.f})
    for(float d: {0.f,.5f,.99f,1.f,1.01f,1.5f,2.f})
    for(float pitch: {0.f,45.f,90.f,-90.f}) {
        FlexFOVTransition.Value={lo,hi};
        FlexFOVVertStereo.Value=true;
        FlexFOVStereographic.Value=pitch<0; // full radial takes precedence
        float stereo=std::round(CurrentStereoBlend(pitch,fov)*64)/64;
        auto c=MakeRayCtx(fov,d,stereo,lo,hi,aspect);
        InverseLut lut; lut.Build(c);
        float prev=-1;
        for(int i=0;i<=12;++i) {
            float x=i/12.f;
            auto edge=ScreenToRay(x,0,c);
            float angle=std::atan2(std::fabs(edge.x),-edge.z);
            assert(angle>prev);
            prev=angle;
            for(int j=0;j<=8;++j) {
                float y=j/8.f/aspect;
                auto r=ScreenToRay(x,y,c);
                float u=0,v=0;
                bool ok=ForwardProject({r.x,r.y,-r.z},c,u,v);
                if(!ok || !(std::max(std::fabs(u-x),std::fabs(v-y))*960<=.25f))
                    if(failures++<8) std::printf("domain %g %g-%g fov=%g d=%g blend=%g xy=%g,%g got=%g,%g ok=%d\n",aspect,lo,hi,fov,d,stereo,x,y,u,v,ok);
                // The seed table must reach the same visible solution.
                float lu=0,lv=0;
                bool lok=ForwardProject({r.x,r.y,-r.z},c,lu,lv,&lut);
                if(!lok || !(std::max(std::fabs(lu-x),std::fabs(lv-y))*960<=.25f))
                    if(failures++<8) std::printf("lut domain %g %g-%g fov=%g d=%g blend=%g xy=%g,%g got=%g,%g ok=%d\n",aspect,lo,hi,fov,d,stereo,x,y,lu,lv,lok);
                checks+=2;
            }
        }
        for(int lon=-180;lon<=180;lon+=10)
        for(int lat=-80;lat<=80;lat+=20) {
            auto r=LatLonToRay(lat*FLEXFOV_DEG2RAD,lon*FLEXFOV_DEG2RAD);
            float u=0,v=0;
            const bool okPlain=ForwardProject(r,c,u,v);
            const bool plain=okPlain && std::fabs(u)<=1 && std::fabs(v)*aspect<=1;
            float lu=0,lv=0;
            const bool okSeeded=ForwardProject(r,c,lu,lv,&lut);
            const bool seeded=okSeeded && std::fabs(lu)<=1 && std::fabs(lv)*aspect<=1;
            // The table never moves a visible direction: both paths must agree
            // within 0.25 px. Exactly on the image edge the strict inside test
            // can tip either way for the same point, so agreement is by position.
            const bool same=okPlain && okSeeded && std::max(std::fabs(u-lu),std::fabs(v-lv))*960<=.25f;
            if((plain||seeded) && !same)
                if(failures++<8) std::printf("lut visibility fov=%g d=%g lat=%d lon=%d plain=%d seeded=%d u=%.5f v=%.5f lu=%.5f lv=%.5f\n",fov,d,lat,lon,plain,seeded,u,v*aspect,lu,lv*aspect);
            if(!plain) continue;
            auto diff=ScreenToRay(u,v,c)-Vec3(r.x,r.y,-r.z);
            assert(Dot3(diff,diff)<1e-8f);
        }
    }
    FlexFOVTransition.Value={160,300};
    FlexFOVVertStereo.Value=FlexFOVStereographic.Value=false;
    std::printf("%d domain checks, %d failures\n",checks,failures);
    return failures;
}
int main() {
    if(lensDomains()) return 1;
    regressions();
    sweep();
    int tested=0, failures=0; float worst=0;
    for(float fov: {90.f,110.f,140.f,160.f,200.f,240.f,280.f,320.f})
    for(float stereo: {0.f,0.25f,0.5f,0.75f,1.f})
    for(float aspect: {1.3333333f,1.7777778f,2.3333333f}) {
        const auto c = MakeRayCtx(fov,1.f,stereo,160.f,300.f,aspect);
        InverseLut lut; lut.Build(c);
        for(int seeded=0;seeded<2;++seeded)
        for(int iy=-8;iy<=8;++iy) for(int ix=-12;ix<=12;++ix) {
            float x=ix/12.f, y=iy/8.f/aspect;
            auto ray = ScreenToRay(x,y,c);
            float sx=0,sy=0;
            bool ok=ForwardProject({ray.x,ray.y,-ray.z},c,sx,sy,seeded?&lut:nullptr);
            float pixels=std::max(std::fabs(sx-x),std::fabs(sy-y))*960.f;
            ++tested;
            if(!ok || !std::isfinite(pixels) || pixels>0.25f) {
                if(failures++<12) std::printf("FAIL fov=%g stereo=%g xy=%g,%g result=%g,%g ok=%d error=%gpx\n",fov,stereo,x,y,sx,sy,ok,pixels);
            }
            worst=std::max(worst,pixels);
        }
    }
    std::printf("%d projection round trips; %d failures; worst error %.6fpx at 1920 width\n",tested,failures,worst);
    return failures ? 1 : 0;
}
'''
out = root / 'build/flexfov-tests'
out.mkdir(parents=True, exist_ok=True)
(out / 'projection.cpp').write_text(prefix + body + planner_prefix + planner_body + tests)
if '--generate-only' not in sys.argv:
    subprocess.run(['cl', '/nologo', '/std:c++20', '/EHsc', '/O2', 'projection.cpp', '/Fe:projection.exe'], cwd=out, check=True)
    subprocess.run([str(out / 'projection.exe')], cwd=out, check=True)
