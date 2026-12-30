#include "stdafx.h"
#include "flashlight_source.h"
#include "light_environment_sampler.h"
#include "level.h"
#include "debug_renderer.h"
#include "entity_alive.h"
#include "../xrCDB/xr_area.h"
#include "../Include/xrRender/DebugRender.h"

int g_ai_flashlight_perception = 1;
int g_ai_flashlight_debug = 0;
int g_ai_flashlight_deterministic = 0;
int g_ai_flashlight_ray_budget = 192;
int g_ai_flashlight_stream = 0;
int g_ai_flashlight_pair_filter = 0;

namespace flashlight_perception
{
    STuning& tuning()
    {
        static STuning t =
            {
                0.01f,   // E0
                1.5f,    // C_lo
                15.f,    // C_hi
                0.95f,   // att_range_factor
                0.05f,   // hit_pull_back
                0.6f,    // inner_cone_factor
                400,     // hit_lifetime_ms
                6,       // actor_rays_per_frame
                2,       // npc_rays_per_frame
                12,      // npc_rays_cap_per_frame
                48,      // pattern_size
                2000,    // stale_ms
                2,       // env_cells_per_frame
                16,      // env_occ_rays_per_frame
                500,     // env_dynamic_occ_ttl_ms
                4.f,     // gain_lamp
                1.5f,    // gain_beam
                1.f,     // gain_spot
                0.5f,    // decay
                2.f,     // A_max
                0.3f,    // rearm
                10000,   // cooldown_ms
                0.05f,   // stream_floor
                0.05f,   // R_lo
                0.5f,    // R_hi
                1.f,     // k_glare
                0.05f,   // k_side
                0.002f,  // k_th
                1.f,     // d0
                250.f,   // lamp_max_dist
                1.5f,    // danger_mult
                3.9f,    // k_fog
                0.02f,   // k_rain
                0.0005f, // sigma_air
                500.f,   // fog_clear
            };
        return t;
    }
}

using namespace flashlight_perception;

void flashlight_perception::load_tuning_config()
{
    STuning& t = tuning();
    static const char* sec = "flashlight_perception";
    if (!pSettings || !pSettings->section_exist(sec))
        return;
#define XF(field) t.field = READ_IF_EXISTS(pSettings, r_float, sec, #field, t.field)
#define XU(field) t.field = READ_IF_EXISTS(pSettings, r_u32, sec, #field, t.field)
    XF(E0);
    XF(C_lo);
    XF(C_hi);
    XF(att_range_factor);
    XF(hit_pull_back);
    XF(inner_cone_factor);
    XU(hit_lifetime_ms);
    XU(actor_rays_per_frame);
    XU(npc_rays_per_frame);
    XU(npc_rays_cap_per_frame);
    XU(pattern_size);
    XU(stale_ms);
    XU(env_cells_per_frame);
    XU(env_occ_rays_per_frame);
    XU(env_dynamic_occ_ttl_ms);
    XF(gain_lamp);
    XF(gain_beam);
    XF(gain_spot);
    XF(decay);
    XF(A_max);
    XF(rearm);
    XF(stream_floor);
    XF(R_lo);
    XF(R_hi);
    XF(k_glare);
    XF(k_side);
    XF(k_th);
    XF(d0);
    XF(lamp_max_dist);
    XF(danger_mult);
    XF(k_fog);
    XF(k_rain);
    XF(sigma_air);
    XF(fog_clear);
#undef XF
#undef XU
    t.cooldown_ms = u32(1000.f * READ_IF_EXISTS(pSettings, r_float, sec, "cooldown", float(t.cooldown_ms) / 1000.f));
    t.pattern_size = _max(1u, t.pattern_size);
}

// light level at a spot the beam lights, without that beam
static float ambient_for_hit(const Fvector& P, const Fvector& N, const CFlashlightSource& source)
{
    return Level().light_environment().ambient(P, &N, &source);
}

//////////////////////////////////////////////////////////////////////////
// CFlashlightSource
//////////////////////////////////////////////////////////////////////////
CFlashlightSource::CFlashlightSource()
    : item_id(u16(-1)), owner_id(u16(-1)), range(0.f), half_angle(0.f), intensity(0.f), is_actor(false),
      update_frame(0), update_time(0), ray_cursor(0), pattern_jitter(0.f), m_hit_head(0), m_hit_num(0)
{
    position.set(0.f, 0.f, 0.f);
    direction.set(0.f, 0.f, 1.f);
    own_lights[0] = own_lights[1] = nullptr;
}

void CFlashlightSource::set(const SFlashlightParams& p)
{
    item_id = p.item_id;
    owner_id = p.owner_id;
    position = p.position;
    direction = p.direction;
    range = p.range;
    half_angle = p.half_angle;
    intensity = p.intensity;
    is_actor = p.is_actor;
    own_lights[0] = p.own_lights[0];
    own_lights[1] = p.own_lights[1];
}

void CFlashlightSource::add_hit(const SFlashlightHit& hit)
{
    m_hits[m_hit_head] = hit;
    m_hit_head = (m_hit_head + 1) % MAX_HITS;
    if (m_hit_num < MAX_HITS)
        ++m_hit_num;
}

//////////////////////////////////////////////////////////////////////////
// CFlashlightBeamSampler
//////////////////////////////////////////////////////////////////////////
u32 CFlashlightBeamSampler::sample(CFlashlightSource& s, u32 num_rays, u32 now_ms, SFlashlightStats& stats)
{
    const STuning& t = tuning();
    const u32 pattern = _max(1u, t.pattern_size);
    const float theta_max = _min(s.half_angle, PI_DIV_2);
    const bool deterministic = !!g_ai_flashlight_deterministic;

    Fvector axis = s.direction;
    Fvector up, right;
    Fvector::generate_orthonormal_basis_normalized(axis, up, right);

    xr_vector<CObject*> ignore;
    if (CObject* O = Level().Objects.net_Find(s.owner_id))
        ignore.push_back(O);
    if (CObject* O = Level().Objects.net_Find(s.item_id))
        ignore.push_back(O);

    const float solid_angle = 2.f * PI * (1.f - _cos(theta_max));
    const Fvector* verts = Level().ObjectSpace.GetStaticVerts();
    const CDB::TRI* tris = Level().ObjectSpace.GetStaticTris();

    u32 cast = 0;
    for (u32 i = 0; i < num_rays; ++i)
    {
        Fvector dir = axis;
        float cos_theta = 1.f;
        const bool centre = s.is_actor && i == 0;
        if (!centre)
        {
            const u32 k = s.ray_cursor++;
            const u32 idx = k % pattern;
            if (idx == 0)
                s.pattern_jitter = deterministic ? 0.f : ::Random.randF(0.f, PI_MUL_2);
            const float theta = theta_max * _sqrt((float(idx) + 0.5f) / float(pattern));
            const float phi = float(idx) * 2.39996323f + s.pattern_jitter;
            const float sin_theta = _sin(theta);
            cos_theta = _cos(theta);
            dir.mul(cos_theta);
            dir.mad(right, _cos(phi) * sin_theta);
            dir.mad(up, _sin(phi) * sin_theta);
            dir.normalize_safe();
        }

        collide::rq_result R;
        ++cast;
        ++stats.beam_rays;
        const BOOL picked = Level().ObjectSpace.RayPick(s.position, dir, s.range,
                                                        collide::rq_target(collide::rqtBoth | collide::rqtObstacle), R, ignore);
        if (!picked)
        {
            ++stats.beam_rays_open;
            continue;
        }
        if (R.O)
        {
            // doors, props and bodies block the beam but do not make a spot
            ++stats.beam_rays_blocked;
            continue;
        }
        ++stats.beam_rays_static;

        const float d = R.range;
        const float att = attenuation(d, s.range);
        if (att <= 0.f)
            continue;

        const CDB::TRI& T = tris[R.element];
        Fvector n;
        n.mknormal(verts[T.verts[0]], verts[T.verts[1]], verts[T.verts[2]]);
        if (n.dotproduct(dir) > 0.f)
            n.invert();
        const float cos_inc = _max(0.f, -n.dotproduct(dir));

        SFlashlightHit h;
        h.position.mad(s.position, dir, d - t.hit_pull_back);
        h.normal = n;
        h.ray_dir = dir;
        h.distance = d;
        h.cone_weight = cone_factor(cos_theta, s.half_angle);
        h.patch_area = solid_angle / float(pattern) * d * d / _max(cos_inc, 0.1f);
        h.e_torch = s.intensity * h.cone_weight * att * cos_inc;
        h.e_ambient = ambient_for_hit(h.position, h.normal, s);
        h.contrast = ramp(h.e_torch / (h.e_ambient + t.E0), t.C_lo, t.C_hi);
        h.triangle = u32(R.element);
        h.time_ms = now_ms;
        s.add_hit(h);
    }
    return cast;
}

//////////////////////////////////////////////////////////////////////////
// CFlashlightSourceRegistry
//////////////////////////////////////////////////////////////////////////
CFlashlightSourceRegistry::CFlashlightSourceRegistry()
    : m_npc_cursor(0), m_next_stats_log(0), m_debug_ray_head(0)
{
    m_frame = SFlashlightStats();
    m_last = SFlashlightStats();
}

CFlashlightSourceRegistry::~CFlashlightSourceRegistry()
{
    clear();
}

void CFlashlightSourceRegistry::clear()
{
    for (CFlashlightSource* s : m_sources)
        xr_delete(s);
    m_sources.clear();
    m_npc_cursor = 0;
}

bool CFlashlightSourceRegistry::owner_valid(u16 owner_id)
{
    CObject* O = Level().Objects.net_Find(owner_id);
    if (!O)
        return false;
    CEntityAlive* entity = smart_cast<CEntityAlive*>(O);
    return !entity || !!entity->g_Alive();
}

const CFlashlightSource* CFlashlightSourceRegistry::find(u16 item_id) const
{
    for (const CFlashlightSource* s : m_sources)
        if (s->item_id == item_id)
            return s;
    return nullptr;
}

void CFlashlightSourceRegistry::update_source(const SFlashlightParams& p)
{
    if (!owner_valid(p.owner_id))
    {
        remove_source(p.item_id);
        return;
    }

    CFlashlightSource* source = nullptr;
    for (CFlashlightSource* s : m_sources)
    {
        if (s->item_id == p.item_id)
        {
            source = s;
            break;
        }
    }
    if (!source)
    {
        source = xr_new<CFlashlightSource>();
        m_sources.push_back(source);
    }
    else if (source->owner_id != p.owner_id)
        source->clear_hits(); // the item changed hands

    source->set(p);
    source->update_frame = Device.dwFrame;
    source->update_time = Device.dwTimeGlobal;
}

void CFlashlightSourceRegistry::remove_source(u16 item_id)
{
    for (u32 i = 0; i < m_sources.size(); ++i)
    {
        if (m_sources[i]->item_id == item_id)
        {
            xr_delete(m_sources[i]);
            m_sources.erase(m_sources.begin() + i);
            return;
        }
    }
}

void CFlashlightSourceRegistry::on_frame()
{
    PROF_EVENT("CFlashlightSourceRegistry::on_frame", PROF_CAT(AI))

    m_last = m_frame;
    m_frame = SFlashlightStats();

    CTimer timer;
    timer.Start();

    const u32 now = Device.dwTimeGlobal;
    const STuning& t = tuning();

    for (u32 i = 0; i < m_sources.size();)
    {
        CFlashlightSource* s = m_sources[i];
        if (!owner_valid(s->owner_id) || now - s->update_time > t.stale_ms)
        {
            xr_delete(s);
            m_sources.erase(m_sources.begin() + i);
            continue;
        }
        ++i;
    }

    if (!g_ai_flashlight_perception)
    {
        for (CFlashlightSource* s : m_sources)
            s->clear_hits();
    }
    else if (!m_sources.empty())
    {
        // actor sources first, they are sampled every frame
        for (CFlashlightSource* s : m_sources)
            if (s->is_actor)
                m_sampler.sample(*s, t.actor_rays_per_frame, now, m_frame);

        // NPC sources share a per-frame ray cap and take turns
        u32 budget = t.npc_rays_cap_per_frame;
        const u32 count = m_sources.size();
        u32 served = 0;
        for (u32 n = 0; n < count && budget >= t.npc_rays_per_frame; ++n)
        {
            CFlashlightSource* s = m_sources[(m_npc_cursor + n) % count];
            if (s->is_actor)
                continue;
            m_sampler.sample(*s, t.npc_rays_per_frame, now, m_frame);
            budget -= t.npc_rays_per_frame;
            served = n + 1;
        }
        m_npc_cursor = (m_npc_cursor + served) % count;
    }

    m_frame.sources = m_sources.size();
    for (const CFlashlightSource* s : m_sources)
    {
        if (s->is_actor)
            ++m_frame.sources_actor;
        m_frame.hits_alive += s->for_each_hit(now, t.hit_lifetime_ms, [](const SFlashlightHit&)
                                              {
                                              });
    }
    m_frame.ms_sources = timer.GetElapsed_sec() * 1000.f;

    if ((g_ai_flashlight_debug & 8) && now >= m_next_stats_log)
    {
        m_next_stats_log = now + 1000;
        print_stats();
    }
}

void CFlashlightSourceRegistry::print_stats() const
{
    const SFlashlightStats& s = m_last;
    Msg("flashlight perception: sources %u (actor %u), hits alive %u", s.sources, s.sources_actor, s.hits_alive);
    Msg("  beam rays %u (static %u, blocked %u, open %u)", s.beam_rays, s.beam_rays_static, s.beam_rays_blocked,
        s.beam_rays_open);
    Msg("  observers %u, pairs %u (filtered out %u, starved %u)", s.observers, s.pairs, s.pairs_filtered,
        s.pairs_starved);
    Msg("  observer rays lamp %u, spot %u, beam %u (budget %d), back-trace %u; budget overruns %u", s.los_rays_lamp,
        s.los_rays_spot, s.los_rays_beam, g_ai_flashlight_ray_budget, s.los_rays_backtrace, s.budget_overruns);
    Msg("  events %u, stream calls %u", s.events, s.stream_calls);
    Msg("  environment queries %u (cache hits %u = %.0f%%, misses %u), new cells %u, rays %u", s.env_queries,
        s.env_cache_hits, s.env_queries ? 100.f * float(s.env_cache_hits) / float(s.env_queries) : 0.f,
        s.env_cache_misses, s.env_cells_built, s.env_rays);
    Msg("  main thread ms: sources %.3f, environment %.3f, observers %.3f, total %.3f%s", s.ms_sources,
        s.ms_environment, s.ms_observers, s.ms_sources + s.ms_environment + s.ms_observers,
        g_ai_flashlight_deterministic ? " (deterministic)" : "");
}

void CFlashlightSourceRegistry::note_debug_ray(const Fvector& from, const Fvector& to, u32 color)
{
    SDebugRay& r = m_debug_rays[m_debug_ray_head++ % (sizeof(m_debug_rays) / sizeof(m_debug_rays[0]))];
    r.from = from;
    r.to = to;
    r.color = color;
    r.time_ms = Device.dwTimeGlobal;
}

bool CFlashlightSourceRegistry::render_debug()
{
    CDebugRenderer& dr = Level().debug_renderer();
    const u32 now = Device.dwTimeGlobal;

    bool drew_rays = false;
    if (g_ai_flashlight_debug & 4)
    {
        const u32 n = sizeof(m_debug_rays) / sizeof(m_debug_rays[0]);
        for (u32 i = 0; i < n && i < m_debug_ray_head; ++i)
        {
            const SDebugRay& r = m_debug_rays[i];
            if (now - r.time_ms > 500)
                continue;
            dr.draw_line(Fidentity, r.from, r.to, r.color, false);
            drew_rays = true;
        }
    }

    if (!(g_ai_flashlight_debug & 2) || m_sources.empty())
        return drew_rays;
    const u32 lifetime = tuning().hit_lifetime_ms;

    for (const CFlashlightSource* s : m_sources)
    {
        const u32 axis_color = s->is_actor ? color_xrgb(255, 255, 0) : color_xrgb(255, 128, 0);
        const float len = _min(s->range, 10.f);

        Fvector tip;
        tip.mad(s->position, s->direction, len);
        dr.draw_line(Fidentity, s->position, tip, axis_color, false);
        dr.draw_aabb(s->position, 0.05f, 0.05f, 0.05f, axis_color, false);

        if (s->half_angle < PI_DIV_2)
        {
            Fvector axis = s->direction, up, right;
            Fvector::generate_orthonormal_basis_normalized(axis, up, right);
            const float r = len * tanf(s->half_angle);
            for (int i = 0; i < 4; ++i)
            {
                Fvector edge = tip;
                edge.mad(((i & 1) ? up : right), (i & 2) ? -r : r);
                dr.draw_line(Fidentity, s->position, edge, color_xrgb(128, 128, 0), false);
            }
        }

        s->for_each_hit(now, lifetime, [&](const SFlashlightHit& h)
                        {
                            const u32 c = u32(clampr(h.contrast, 0.f, 1.f) * 255.f);
                            const u32 color = color_xrgb(c, 255 - c, 64);
                            dr.draw_aabb(h.position, 0.04f, 0.04f, 0.04f, color, false);
                            Fvector n_tip;
                            n_tip.mad(h.position, h.normal, 0.25f);
                            dr.draw_line(Fidentity, h.position, n_tip, color, false);
                        });
    }
    return true;
}
