#include "stdafx.h"
#include "light_environment_sampler.h"
#include "flashlight_source.h"
#include "level.h"
#include "debug_renderer.h"
#include "../xrCDB/xr_area.h"
#include "../xrEngine/IGame_Persistent.h"
#include "../xrEngine/Environment.h"

using namespace flashlight_perception;

namespace
{
    const float SKY_RAY_RANGE = 50.f;
    const float SUN_RAY_RANGE = 500.f;
    const float LIGHT_QUERY_HALF_SIZE = 0.1f;
    const float MIN_LIGHT_TERM = 1e-4f;
    const u32 DEBUG_QUERY_LIFETIME_MS = 3000;

    struct SLightCandidate
    {
        IRender_Light* light;
        float distance;
        float estimate; // without occlusion
    };
}

CLightEnvironmentSampler::CLightEnvironmentSampler(SFlashlightStats* stats)
    : m_stats(stats), m_new_cells(0), m_occ_rays(0), m_debug_head(0)
{
    // upper hemisphere, equal area rings (a Vogel spiral); the exact table of CROS_impl is not exported
    for (u32 i = 0; i < SKY_RAYS; ++i)
    {
        const float y = 1.f - (float(i) + 0.5f) / float(SKY_RAYS);
        const float r = _sqrt(1.f - y * y);
        const float phi = float(i) * 2.39996323f;
        m_sky_dirs[i].set(r * _cos(phi), y, r * _sin(phi));
    }
    ZeroMemory(m_debug, sizeof(m_debug));
}

void CLightEnvironmentSampler::clear()
{
    m_cells.clear();
    m_new_cells = 0;
    m_occ_rays = 0;
    ZeroMemory(m_debug, sizeof(m_debug));
    m_debug_head = 0;
}

void CLightEnvironmentSampler::on_frame()
{
    m_new_cells = 0;
    m_occ_rays = 0;

    // least recently used cells go first once the cache is full
    if (m_cells.size() > MAX_CELLS)
    {
        xr_vector<u32> uses;
        uses.reserve(m_cells.size());
        for (const auto& kv : m_cells)
            uses.push_back(kv.second.last_use);
        const size_t cut = uses.size() / 4;
        std::nth_element(uses.begin(), uses.begin() + cut, uses.end());
        const u32 threshold = uses[cut];

        xr_vector<u64> drop;
        for (const auto& kv : m_cells)
            if (kv.second.last_use < threshold)
                drop.push_back(kv.first);
        for (u64 key : drop)
            m_cells.erase(key);
    }
}

u64 CLightEnvironmentSampler::cell_key(const Fvector& P)
{
    const s32 ix = s32(floorf(P.x));
    const s32 iy = s32(floorf(P.y));
    const s32 iz = s32(floorf(P.z));
    return (u64(ix & 0x1FFFFF)) | (u64(iy & 0x1FFFFF) << 21) | (u64(iz & 0x1FFFFF) << 42);
}

CLightEnvironmentSampler::SCell* CLightEnvironmentSampler::build_cell(u64 key, const Fvector& P)
{
    SCell& c = m_cells[key];
    c.last_use = Device.dwFrame;
    c.occ_count = 0;
    c.occ_next = 0;

    CObjectSpace& space = Level().ObjectSpace;

    u32 open = 0;
    for (u32 i = 0; i < SKY_RAYS; ++i)
        if (!space.RayTest(P, m_sky_dirs[i], SKY_RAY_RANGE, collide::rqtStatic, nullptr, nullptr))
            ++open;
    c.sky_vis = float(open) / float(SKY_RAYS);

    Fvector to_sun = g_pGamePersistent->Environment().CurrentEnv->sun_dir;
    to_sun.invert();
    to_sun.normalize_safe();
    c.sun_vis = (to_sun.y > 0.f && !space.RayTest(P, to_sun, SUN_RAY_RANGE, collide::rqtStatic, nullptr, nullptr)) ? 1.f : 0.f;

    ++m_new_cells;
    ++m_stats->env_cells_built;
    m_stats->env_rays += SKY_RAYS + 1;
    return &c;
}

// the cell for P, built when the per-frame budget allows; otherwise the nearest cached neighbour, or null
CLightEnvironmentSampler::SCell* CLightEnvironmentSampler::find_cell(const Fvector& P, bool& built)
{
    built = false;
    const u64 key = cell_key(P);
    auto it = m_cells.find(key);
    if (it != m_cells.end())
    {
        ++m_stats->env_cache_hits;
        it->second.last_use = Device.dwFrame;
        return &it->second;
    }

    ++m_stats->env_cache_misses;
    if (m_new_cells < tuning().env_cells_per_frame)
    {
        built = true;
        return build_cell(key, P);
    }

    SCell* best = nullptr;
    float best_d = flt_max;
    for (int dx = -1; dx <= 1; ++dx)
        for (int dy = -1; dy <= 1; ++dy)
            for (int dz = -1; dz <= 1; ++dz)
            {
                if (!dx && !dy && !dz)
                    continue;
                Fvector Q = P;
                Q.x += float(dx);
                Q.y += float(dy);
                Q.z += float(dz);
                auto n = m_cells.find(cell_key(Q));
                if (n == m_cells.end())
                    continue;
                const float d = float(dx * dx + dy * dy + dz * dz);
                if (d < best_d)
                {
                    best_d = d;
                    best = &n->second;
                }
            }
    if (best)
        best->last_use = Device.dwFrame;
    return best;
}

// free_ray: the rays of a cell that was just built are not counted against the per-frame budget
float CLightEnvironmentSampler::light_occlusion(const Fvector& P, const IRender_Light* L, SCell* cell, bool free_ray)
{
    const u32 now = Device.dwTimeGlobal;
    const bool is_static = L->get_is_static();

    SLightOcc* entry = nullptr;
    if (cell)
    {
        for (u32 i = 0; i < cell->occ_count; ++i)
        {
            if (cell->occ[i].light == L)
            {
                entry = &cell->occ[i];
                break;
            }
        }
        // static and baked lights never move: valid for the life of the level
        if (entry && (entry->is_static || now - entry->time_ms <= tuning().env_dynamic_occ_ttl_ms))
            return entry->occ;
    }

    // out of rays: a stale answer is better than none, and with none the light counts as open
    if (!free_ray && m_occ_rays >= tuning().env_occ_rays_per_frame)
        return entry ? entry->occ : 1.f;

    Fvector to_point;
    to_point.sub(P, L->get_position());
    const float d = to_point.magnitude();
    float occ = 1.f;
    if (d > 0.1f)
    {
        to_point.div(d);
        occ = Level().ObjectSpace.RayTest(L->get_position(), to_point, d - 0.1f, collide::rqtStatic, nullptr, nullptr) ? 0.f : 1.f;
        ++m_occ_rays;
        ++m_stats->env_rays;
    }

    if (cell)
    {
        if (!entry)
        {
            if (cell->occ_count < MAX_LIGHT_OCC)
                entry = &cell->occ[cell->occ_count++];
            else
            {
                entry = &cell->occ[cell->occ_next];
                cell->occ_next = (cell->occ_next + 1) % MAX_LIGHT_OCC;
            }
        }
        entry->light = L;
        entry->occ = occ;
        entry->time_ms = now;
        entry->is_static = is_static;
    }
    return occ;
}

float CLightEnvironmentSampler::light_term(const Fvector& P, SCell* cell, bool cell_built,
                                           const CFlashlightSource* exclude)
{
    g_SpatialSpaceLights->q_box(m_spatial, 0, STYPE_LIGHTSOURCE | STYPE_LIGHTSOURCEHEMI, P,
                                Fvector().set(LIGHT_QUERY_HALF_SIZE, LIGHT_QUERY_HALF_SIZE, LIGHT_QUERY_HALF_SIZE));

    SLightCandidate cand[MAX_LIGHTS];
    u32 count = 0;

    for (ISpatialShared& sp : m_spatial)
    {
        IRender_Light* L = sp->dcast_Light();
        if (!L || !L->get_active() || L->get_hud_mode())
            continue;
        const IRender_Light::LT type = L->get_type();
        if (type != IRender_Light::POINT && type != IRender_Light::SPOT)
            continue;
        if (exclude && exclude->is_own_light(L))
            continue;

        const Fvector& Lp = L->get_position();
        Fvector to_point;
        to_point.sub(P, Lp);
        const float d = to_point.magnitude();
        const float range = L->get_range();
        if (d >= range)
            continue;

        float a0, a1, a2, falloff;
        float a;
        const bool baked = L->get_is_static() && L->get_attenuation(a0, a1, a2, falloff);
        const float denom = baked ? (a0 + a1 * d + a2 * d * d) : 0.f;
        if (baked && denom > EPS)
            a = _max(0.f, 1.f / denom - d * falloff); // what CROS_impl does with baked lights
        else
            a = attenuation(d, range); // what the renderer does with dynamic ones, and with baked ones without usable parameters
        if (!_valid(a))
            continue; // a bad light parameter must not poison the sum

        float cone = 1.f;
        if (type == IRender_Light::SPOT && d > EPS)
        {
            const float cos_phi = L->get_rotation().dotproduct(to_point) / d;
            cone = cone_factor(cos_phi, L->get_cone() * 0.5f);
        }

        const Fcolor c = L->get_color();
        const float est = luma(c.r, c.g, c.b) * a * cone;
        if (est < MIN_LIGHT_TERM)
            continue;

        // keep the strongest MAX_LIGHTS
        u32 slot = count;
        if (count < MAX_LIGHTS)
            ++count;
        else
        {
            slot = 0;
            for (u32 i = 1; i < MAX_LIGHTS; ++i)
                if (cand[i].estimate < cand[slot].estimate)
                    slot = i;
            if (cand[slot].estimate >= est)
                continue;
        }
        cand[slot].light = L;
        cand[slot].distance = d;
        cand[slot].estimate = est;
    }
    m_spatial.clear();

    float sum = 0.f;
    for (u32 i = 0; i < count; ++i)
        sum += cand[i].estimate * light_occlusion(P, cand[i].light, cell, cell_built);
    return sum;
}

float CLightEnvironmentSampler::ambient(const Fvector& P, const Fvector* N, const CFlashlightSource* exclude,
                                        SBreakdown* out)
{
    PROF_EVENT("CLightEnvironmentSampler::ambient", PROF_CAT(AI))

    CTimer timer;
    timer.Start();
    ++m_stats->env_queries;

    const CEnvDescriptorMixer& env = *g_pGamePersistent->Environment().CurrentEnv;

    bool built = false;
    SCell* cell = find_cell(P, built);

    SBreakdown b;
    b.weather = luma(env.ambient.x, env.ambient.y, env.ambient.z);

    // without any cached cell assume the open air: more ambient means less contrast, fewer false alarms
    const float sky_vis = cell ? cell->sky_vis : 1.f;
    const float sun_vis = cell ? cell->sun_vis : 1.f;
    b.sky = luma(env.hemi_color.x, env.hemi_color.y, env.hemi_color.z) * sky_vis;

    float facing = 1.f;
    if (N)
    {
        Fvector to_sun = env.sun_dir;
        to_sun.invert();
        facing = _max(0.f, N->dotproduct(to_sun));
    }
    b.sun = luma(env.sun_color.x, env.sun_color.y, env.sun_color.z) * sun_vis * facing;

    b.lights = light_term(P, cell, built, exclude);

    if (out)
        *out = b;
    m_stats->ms_environment += timer.GetElapsed_sec() * 1000.f;
    return b.total();
}

void CLightEnvironmentSampler::note_debug_query(const Fvector& P, float value)
{
    SDebugQuery& q = m_debug[m_debug_head];
    m_debug_head = (m_debug_head + 1) % (sizeof(m_debug) / sizeof(m_debug[0]));
    q.position = P;
    q.value = value;
    q.time_ms = Device.dwTimeGlobal;
}

bool CLightEnvironmentSampler::render_debug()
{
    if (!(g_ai_flashlight_debug & 2))
        return false;

    CDebugRenderer& dr = Level().debug_renderer();
    const u32 now = Device.dwTimeGlobal;
    bool drew = false;
    for (const SDebugQuery& q : m_debug)
    {
        if (!q.time_ms || now - q.time_ms > DEBUG_QUERY_LIFETIME_MS)
            continue;
        // blue (dark) to white (bright), the same scale as the contrast ramp's denominators
        const u32 v = u32(clampr(q.value, 0.f, 1.f) * 255.f);
        const u32 color = color_xrgb(v, v, 255);
        dr.draw_aabb(q.position, 0.08f, 0.08f, 0.08f, color, false);
        Fvector tip;
        tip.set(q.position).add(Fvector().set(0.f, 0.25f + 0.5f * clampr(q.value, 0.f, 1.f), 0.f));
        dr.draw_line(Fidentity, q.position, tip, color, false);
        drew = true;
    }
    return drew;
}
