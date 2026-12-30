#pragma once

// NPC flashlight perception: light environment sampler.
//
// How much light is there at a point, as a game-side, renderer-independent estimate. The engine's own object
// luminocity (CROS_impl) ignores every dynamic light on R2-R4 (lamps, campfires, torches), so perception can't use it.
//
//   E_amb = luma(weather ambient)
//         + luma(hemi) * sky_vis(P)
//         + luma(sun)  * sun_vis(P) * max(0, dot(N, -sun_dir))
//         + sum over nearby lights: luma(color) * falloff(d) * cone * occlusion
//
// The geometry terms (sky_vis, sun_vis, per-light occlusion) are cached in 1 m cells; the weather colours and the
// light colours and states are read live on every query. Main thread only.

#include "../xrCDB/ISpatial.h"

class CFlashlightSource;
class IRender_Light;
struct SFlashlightStats;

class CLightEnvironmentSampler
{
public:
    struct SBreakdown
    {
        float weather; // luma of the weather ambient
        float sky;     // hemisphere light through the sky rays
        float sun;     // sun (or moon) light
        float lights;  // lamps, torches, campfires, baked lights
        float total() const
        {
            return weather + sky + sun + lights;
        }
    };

    enum
    {
        MAX_CELLS = 8192,
        SKY_RAYS = 8,
        MAX_LIGHTS = 8,   // strongest lights taken into account per query
        MAX_LIGHT_OCC = 8 // cached occlusion results per cell
    };

public:
    explicit CLightEnvironmentSampler(SFlashlightStats* stats);

    // Light level at P. N (optional) is the surface normal for the sun term. The lights of `exclude` (a flashlight
    // source, usually the one being evaluated) are left out; null counts every light.
    float ambient(const Fvector& P, const Fvector* N, const CFlashlightSource* exclude, SBreakdown* out = nullptr);

    // once per frame, before the sources are sampled: resets the per-frame budgets, trims the cache
    void on_frame();
    void clear();

    // remembers a query for drawing (ai_flashlight_debug bit 2)
    void note_debug_query(const Fvector& P, float value);
    // returns true when it drew something (the caller then flushes the debug renderer)
    bool render_debug();

    u32 cell_count() const
    {
        return u32(m_cells.size());
    }

private:
    struct SLightOcc
    {
        const IRender_Light* light;
        float occ; // 0 = blocked, 1 = open
        u32 time_ms;
        bool is_static;
    };

    struct SCell
    {
        float sky_vis;
        float sun_vis;
        u32 last_use; // frame
        u32 occ_count;
        u32 occ_next; // replacement slot once full
        SLightOcc occ[MAX_LIGHT_OCC];
    };

    struct SDebugQuery
    {
        Fvector position;
        float value;
        u32 time_ms;
    };

private:
    static u64 cell_key(const Fvector& P);
    SCell* find_cell(const Fvector& P, bool& built);
    SCell* build_cell(u64 key, const Fvector& P);
    float light_term(const Fvector& P, SCell* cell, bool cell_built, const CFlashlightSource* exclude);
    float light_occlusion(const Fvector& P, const IRender_Light* L, SCell* cell, bool free_ray);

private:
    SFlashlightStats* m_stats;
    xr_unordered_map<u64, SCell> m_cells;
    Fvector m_sky_dirs[SKY_RAYS];
    xr_vector<ISpatialShared> m_spatial; // scratch for the light query
    u32 m_new_cells;                     // built this frame
    u32 m_occ_rays;                      // occlusion rays cast this frame outside a cell build
    SDebugQuery m_debug[32];
    u32 m_debug_head;
};
