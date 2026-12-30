#include "stdafx.h"
#include "pch_script.h"
#include "flashlight_memory_manager.h"
#include "flashlight_source.h"
#include "light_environment_sampler.h"
#include "CustomMonster.h"
#include "entity_alive.h"
#include "visual_memory_manager.h"
#include "script_game_object.h"
#include "ai_space.h"
#include "script_engine.h"
#include "level.h"
#include "profiler.h"
#include "../xrCDB/xr_area.h"
#include "../xrEngine/IGame_Persistent.h"
#include "../xrEngine/Environment.h"

using namespace flashlight_perception;

namespace
{
    // observer line-of-sight rays are limited per frame, for all observers together
    u32 s_budget_frame = u32(-1);
    u32 s_budget_used = 0;

    struct SLosParams
    {
        CVisualMemoryManager* vision;
        u16 owner_id;
        u16 item_id;
        float vis;
        float threshold;
    };

    // skip the light's owner and item (the lamp sits on them), and what the feel vision looks through
    BOOL los_test_callback(const collide::ray_defs&, CObject* object, LPVOID user_data)
    {
        const SLosParams* p = (const SLosParams*)user_data;
        if (object->ID() == p->owner_id || object->ID() == p->item_id)
            return FALSE;
#ifdef SPATIAL_CHANGE
        if (object->SpatialComponent->spatial.type & STYPE_FEELVISIONIGNORE)
            return FALSE;
#endif
        return TRUE;
    }

    // multiplies the materials' transparency along the ray; stops once it drops to the vision's threshold
    BOOL los_result_callback(collide::rq_result& result, LPVOID user_data)
    {
        SLosParams* p = (SLosParams*)user_data;
        p->vis *= p->vision->feel_vision_mtl_transp(result.O, result.element);
        return BOOL(p->vis > p->threshold);
    }

    // fog transmission as the renderer's linear fog
    float fog_transmission(float d)
    {
        if (!g_pGamePersistent || !g_pGamePersistent->Environment().CurrentEnv)
            return 1.f;
        const CEnvDescriptorMixer& env = *g_pGamePersistent->Environment().CurrentEnv;
        const float span = env.fog_far - env.fog_near;
        if (span < EPS)
            return 1.f;
        return 1.f - clampr((d - env.fog_near) / span, 0.f, 1.f);
    }

    CGameObject* find_game_object(u16 id)
    {
        return smart_cast<CGameObject*>(Level().Objects.net_Find(id));
    }
}

LPCSTR CFlashlightMemoryManager::channel_name(EChannel c)
{
    switch (c)
    {
    case ch_lamp:
        return "lamp";
    case ch_beam:
        return "beam";
    case ch_spot:
        return "spot";
    }
    return "";
}

CFlashlightMemoryManager::CFlashlightMemoryManager(CCustomMonster* object)
    : m_object(object), m_enabled(true), m_gain_mult(1.f), m_threshold(1.f), m_pair_priority(false), m_pair_starved(false), m_adapt_item(u16(-1)), m_adapt_frame(u32(-1)), m_adapt_value(0.f)
{
    for (u32 i = 0; i < ch_count; ++i)
        m_channel_mult[i] = 1.f;
}

void CFlashlightMemoryManager::reinit()
{
    m_states.clear();
    m_owner_signals.clear();
    m_events.clear();
    m_stream.clear();
}

void CFlashlightMemoryManager::reload(LPCSTR section)
{
    m_enabled = READ_IF_EXISTS(pSettings, r_bool, section, "flashlight_perception", true) != FALSE;
    m_gain_mult = READ_IF_EXISTS(pSettings, r_float, section, "flashlight_gain_mult", 1.f);
    m_channel_mult[ch_lamp] = READ_IF_EXISTS(pSettings, r_float, section, "flashlight_lamp_mult", 1.f);
    m_channel_mult[ch_beam] = READ_IF_EXISTS(pSettings, r_float, section, "flashlight_beam_mult", 1.f);
    m_channel_mult[ch_spot] = READ_IF_EXISTS(pSettings, r_float, section, "flashlight_spot_mult", 1.f);
    m_threshold = READ_IF_EXISTS(pSettings, r_float, section, "flashlight_threshold", 1.f);
    if (m_threshold < 0.01f)
        m_threshold = 0.01f;
}

void CFlashlightMemoryManager::remove_links(CObject* object)
{
    if (!object)
        return;
    const u16 id = object->ID();
    for (u32 i = 0; i < m_states.size();)
    {
        if (m_states[i].owner_id == id || m_states[i].item_id == id)
            m_states.erase(m_states.begin() + i);
        else
            ++i;
    }
    for (u32 i = 0; i < m_owner_signals.size();)
    {
        if (m_owner_signals[i].owner_id == id)
            m_owner_signals.erase(m_owner_signals.begin() + i);
        else
            ++i;
    }
    for (u32 i = 0; i < m_events.size();)
    {
        if (m_events[i].owner_id == id || m_events[i].item_id == id)
            m_events.erase(m_events.begin() + i);
        else
            ++i;
    }
}

//////////////////////////////////////////////////////////////////////////
// getters
//////////////////////////////////////////////////////////////////////////
float CFlashlightMemoryManager::awareness(u16 owner_id) const
{
    float a = 0.f;
    for (const SSourceState& s : m_states)
    {
        if (owner_id != any_owner && s.owner_id != owner_id)
            continue;
        for (u32 c = 0; c < ch_count; ++c)
            a = _max(a, s.ch[c].awareness);
    }
    return a;
}

bool CFlashlightMemoryManager::signals(u16 owner_id, float (&out)[ch_count]) const
{
    for (u32 c = 0; c < ch_count; ++c)
        out[c] = 0.f;
    for (const SOwnerSignals& o : m_owner_signals)
    {
        if (o.owner_id != owner_id)
            continue;
        for (u32 c = 0; c < ch_count; ++c)
            out[c] = o.signal[c];
        return true;
    }
    return false;
}

//////////////////////////////////////////////////////////////////////////
// helpers
//////////////////////////////////////////////////////////////////////////
CFlashlightMemoryManager::SSourceState* CFlashlightMemoryManager::find_state(u16 item_id)
{
    for (SSourceState& s : m_states)
        if (s.item_id == item_id)
            return &s;
    return nullptr;
}

CFlashlightMemoryManager::SSourceState& CFlashlightMemoryManager::state_for(const CFlashlightSource& source)
{
    if (SSourceState* s = find_state(source.item_id))
    {
        if (s->owner_id != source.owner_id)
        {
            // the item changed hands: a new stimulus

            ZeroMemory(s, sizeof(*s));
            s->item_id = source.item_id;
            s->owner_id = source.owner_id;
            s->armed = true;
        }
        return *s;
    }
    SSourceState fresh;
    ZeroMemory(&fresh, sizeof(fresh));
    fresh.item_id = source.item_id;
    fresh.owner_id = source.owner_id;
    fresh.armed = true;
    m_states.push_back(fresh);
    return m_states.back();
}

bool CFlashlightMemoryManager::pair_allowed(const CFlashlightSource& source, CEntityAlive* owner) const
{
    const int mode = g_ai_flashlight_pair_filter;
    if (mode == 0 || !owner)
        return true;
    if (mode == 1)
    {
        if (m_object->g_Team() == owner->g_Team() && m_object->g_Squad() == owner->g_Squad())
            return false;
        return m_object->tfGetRelationType(owner) != ALife::eRelationTypeFriend;
    }
    return !!m_object->is_relation_enemy(owner);
}

// angular falloff inside the observer's field of view, and a distance falloff against a channel-specific limit
float CFlashlightMemoryManager::view_factor(const SObserver& obs, const Fvector& x, float max_dist) const
{
    Fvector to;
    to.sub(x, obs.eye);
    const float d = to.magnitude();
    if (d > max_dist)
        return 0.f;
    if (d < EPS_L)
        return 1.f;
    to.div(d);
    float cos_alpha = obs.dir.dotproduct(to);
    clamp(cos_alpha, -.99999f, .99999f);
    const float alpha = acosf(cos_alpha);
    const float half_fov = obs.fov * .5f;
    if (alpha > half_fov)
        return 0.f;
    const float angular = 1.f - .5f * (half_fov > EPS ? alpha / half_fov : 0.f);
    const float edge = .8f * max_dist;
    const float distance_falloff = (d <= edge) ? 1.f : (max_dist - d) / (max_dist - edge);
    return angular * distance_falloff;
}

bool CFlashlightMemoryManager::take_ray_budget(SFlashlightStats& stats)
{
    if (s_budget_frame != Device.dwFrame)
    {
        s_budget_frame = Device.dwFrame;
        s_budget_used = 0;
    }
    // pairs that missed rays last time may use the whole budget, the others only three quarters of it, so a
    // starved pair gets served first on a later update
    const u32 total = u32(_max(g_ai_flashlight_ray_budget, 0));
    const u32 limit = m_pair_priority ? total : total - total / 4;
    if (s_budget_used >= limit)
    {
        ++stats.budget_overruns;
        m_pair_starved = true;
        return false;
    }
    ++s_budget_used;
    return true;
}

float CFlashlightMemoryManager::line_of_sight(const SObserver& obs, const Fvector& to, u16 owner_id, u16 item_id)
{
    Fvector dir;
    dir.sub(to, obs.eye);
    const float d = dir.magnitude();
    if (d < 0.1f)
        return 1.f;
    dir.div(d);

    SLosParams params;
    params.vision = &m_object->memory().visual();
    params.owner_id = owner_id;
    params.item_id = item_id;
    params.vis = 1.f;
    params.threshold = m_object->memory().visual().transparency_threshold();

    m_rq.r_clear();
    const collide::ray_defs rd(obs.eye, dir, d - 0.05f, CDB::OPT_CULL,
                               collide::rq_target(collide::rqtStatic | collide::rqtObject | collide::rqtObstacle));
    Level().ObjectSpace.RayQuery(m_rq, rd, los_result_callback, &params, los_test_callback, m_object);

    return (params.vis > params.threshold) ? params.vis : 0.f;
}

//////////////////////////////////////////////////////////////////////////
// channels
//////////////////////////////////////////////////////////////////////////
void CFlashlightMemoryManager::evaluate_source(const SObserver& obs, const CFlashlightSource& source,
                                               SChannelResult (&out)[ch_count], const SSourceState& previous)
{
    evaluate_lamp(obs, source, out[ch_lamp], previous.ch[ch_lamp]);
    evaluate_spot(obs, source, out[ch_spot], previous.ch[ch_spot]);
    evaluate_beam(obs, source, out[ch_beam], previous.ch[ch_beam]);
}

// design 6.1: the lamp seen from the eye; E_eye / E_th is the contrast, and one line-of-sight ray decides.
void CFlashlightMemoryManager::evaluate_lamp(const SObserver& obs, const CFlashlightSource& source,
                                             SChannelResult& out, const SChannelState& previous)
{
    const STuning& t = tuning();
    SFlashlightStats& stats = Level().flashlight_sources().frame();

    const Fvector& p = source.position;
    out.position = p;
    out.stimulus = p;

    const float view = view_factor(obs, p, t.lamp_max_dist);
    if (view <= 0.f)
        return;

    Fvector from_lamp;
    from_lamp.sub(obs.eye, p);
    const float d = from_lamp.magnitude();
    if (d < EPS_L)
        return;
    from_lamp.div(d);

    const float cone = cone_factor(source.direction.dotproduct(from_lamp), source.half_angle);
    const float e_eye = source.intensity * t.k_glare * (cone + t.k_side * (1.f - cone)) / _max(d * d, t.d0 * t.d0) *
                        fog_transmission(d);

    // the eye's adaptation: the light at the observer without this lamp
    const float l_adapt = adaptation(obs, source);
    const float e_th = t.k_th * (l_adapt + t.E0);
    const float ratio = e_th > 0.f ? e_eye / e_th : 0.f;
    out.contrast = ratio;

    // upper bound with a line of sight of 1: below the floor it cannot move awareness, so no ray
    const float bound = ramp(ratio, 1.f, 10.f) * view;
    if (bound < t.stream_floor)
        return;

    if (!take_ray_budget(stats))
    {
        out.signal = previous.signal * 0.8f; // keeps its last value, decaying
        return;
    }
    ++stats.los_rays_lamp;
    const float los = line_of_sight(obs, p, source.owner_id, source.item_id);
    if (g_ai_flashlight_debug & 4)
        Level().flashlight_sources().note_debug_ray(obs.eye, p, los > 0.f ? color_xrgb(0, 255, 0) : color_xrgb(255, 0, 0));
    out.signal = bound * los;
}

//////////////////////////////////////////////////////////////////////////
// spot and beam
//////////////////////////////////////////////////////////////////////////
float CFlashlightMemoryManager::adaptation(const SObserver& obs, const CFlashlightSource& source)
{
    if (m_adapt_item != source.item_id || m_adapt_frame != Device.dwFrame)
    {
        m_adapt_item = source.item_id;
        m_adapt_frame = Device.dwFrame;
        m_adapt_value = Level().light_environment().ambient(obs.eye, nullptr, &source);
    }
    return m_adapt_value;
}

// design 6.2: the patches the beam lights on level geometry. The beam sampler already scored each hit (contrast
// against the light there); here the observer's side is added: is it in view, does the patch face it, is it
// visible against what the eye is adapted to, and a line of sight to the best few.
void CFlashlightMemoryManager::evaluate_spot(const SObserver& obs, const CFlashlightSource& source,
                                             SChannelResult& out, const SChannelState& previous)
{
    const STuning& t = tuning();
    SFlashlightStats& stats = Level().flashlight_sources().frame();

    struct SCandidate
    {
        SFlashlightHit hit;
        float bound; // s_i with a line of sight of 1
    };
    enum
    {
        MAX_CAND = 4
    };
    SCandidate best[MAX_CAND];
    u32 num = 0;

    float l_adapt = -1.f; // the eye's adaptation, only when a hit gets that far

    source.for_each_hit(obs.now_ms, t.hit_lifetime_ms, [&](const SFlashlightHit& h)
                        {
                            if (h.contrast <= 0.f || h.cone_weight <= 0.f)
                                return;
                            Fvector to_eye;
                            to_eye.sub(obs.eye, h.position);
                            const float d = to_eye.magnitude();
                            if (d < EPS_L)
                                return;
                            to_eye.div(d);
                            const float facing = h.normal.dotproduct(to_eye);
                            if (facing <= 0.f)
                                return;
                            const float view = view_factor(obs, h.position, obs.range);
                            if (view <= 0.f)
                                return;
                            const float base = h.cone_weight * h.contrast * facing * view * fog_transmission(d);
                            if (base < 0.01f)
                                return;
                            if (l_adapt < 0.f)
                                l_adapt = adaptation(obs, source);
                            const float s = base * ramp((h.e_ambient + h.e_torch) / (l_adapt + t.E0), t.R_lo, t.R_hi);
                            if (s < 0.01f)
                                return;

                            // keep the MAX_CAND best, sorted by bound
                            u32 pos = num;
                            while (pos > 0 && best[pos - 1].bound < s)
                                --pos;
                            if (pos >= MAX_CAND)
                                return;
                            const u32 last = _min(num, u32(MAX_CAND - 1));
                            for (u32 i = last; i > pos; --i)
                                best[i] = best[i - 1];
                            best[pos].hit = h;
                            best[pos].bound = s;
                            num = _min(num + 1, u32(MAX_CAND));
                        });
    if (!num)
        return;

    float miss = 1.f; // product of (1 - s_i)
    float best_s = 0.f;
    for (u32 i = 0; i < num; ++i)
    {
        const SFlashlightHit& h = best[i].hit;
        if (!take_ray_budget(stats))
        {
            // keep the last value, decaying, unless the rays seen so far already gave more
            out.signal = _max(out.signal, previous.signal * 0.8f);
            break;
        }
        ++stats.los_rays_spot;
        const float los = line_of_sight(obs, h.position, source.owner_id, source.item_id);
        if (g_ai_flashlight_debug & 4)
            Level().flashlight_sources().note_debug_ray(obs.eye, h.position, los > 0.f ? color_xrgb(255, 200, 0) : color_xrgb(255, 0, 0));
        const float s = best[i].bound * los;
        if (s <= 0.f)
            continue;
        miss *= 1.f - clampr(s, 0.f, 1.f);
        if (s > best_s)
        {
            best_s = s;
            out.stimulus = h.position;
            out.position = h.position;
            out.ray_dir = h.ray_dir;
            out.has_ray_dir = true;
            out.contrast = h.e_torch / (h.e_ambient + t.E0);
        }
    }
    out.signal = _max(out.signal, 1.f - miss);
}

// The furthest point toward the lamp, along the best hit's ray, that the observer still sees: where the beam
// comes from (a doorway when the beam enters a room through a door). Runs only when an event fires.
Fvector CFlashlightMemoryManager::back_trace(const SObserver& obs, const CFlashlightSource& source, const Fvector& hit,
                                             const Fvector& ray_dir)
{
    enum
    {
        STEPS = 12
    };
    const float step = 0.75f;
    SFlashlightStats& stats = Level().flashlight_sources().frame();

    Fvector best = hit;
    for (int k = 1; k <= STEPS; ++k)
    {
        Fvector q;
        q.mad(hit, ray_dir, -step * float(k));
        // stop at the lamp
        Fvector to_lamp;
        to_lamp.sub(source.position, q);
        if (to_lamp.dotproduct(ray_dir) >= 0.f)
            break;
        ++stats.los_rays_backtrace;
        if (line_of_sight(obs, q, source.owner_id, source.item_id) > 0.f)
            best = q;
    }
    return best;
}

// design 6.3: the shaft of light scattered by fog or rain. Driven by the weather only (fog distance, rain
// density, air), never by the light's volumetric flag or graphics options.
void CFlashlightMemoryManager::evaluate_beam(const SObserver& obs, const CFlashlightSource& source,
                                             SChannelResult& out, const SChannelState& previous)
{
    if (!g_pGamePersistent || !g_pGamePersistent->Environment().CurrentEnv)
        return;
    if (source.half_angle >= PI - 0.01f)
        return; // omnidirectional: no shaft
    const STuning& t = tuning();
    const CEnvDescriptorMixer& env = *g_pGamePersistent->Environment().CurrentEnv;
    // fog only counts beyond the renderer's ordinary clear-air haze (fog_distance ~450-700 m in clear weather)
    const float fog_excess = _max(0.f, 1.f / _max(env.fog_far, 1.f) - 1.f / _max(t.fog_clear, 1.f));
    const float sigma = t.k_fog * fog_excess + t.k_rain * env.rain_density + t.sigma_air;

    // length of the shaft: up to the first thing the axis hits (the best centred hit), or the range
    float t_max = source.range;
    {
        float best_w = 0.5f;
        source.for_each_hit(obs.now_ms, t.hit_lifetime_ms, [&](const SFlashlightHit& h)
                            {
                                if (h.cone_weight > best_w)
                                {
                                    best_w = h.cone_weight;
                                    t_max = _min(source.range, h.distance);
                                }
                            });
    }
    if (t_max < 1.f)
        return;

    const float tan_a = tanf(_min(source.half_angle, 1.2f));
    enum
    {
        SAMPLES = 6,
        MAX_PICK = 2
    };

    struct SSample
    {
        Fvector pos;
        float t;
        float l;     // scattered light toward the eye
        float bound; // contrast ramp with a black background
        float view;
    };
    SSample picked[MAX_PICK];
    u32 num = 0;
    for (u32 k = 0; k < SAMPLES; ++k)
    {
        SSample s;
        s.t = t_max * (float(k) + 0.5f) / float(SAMPLES);
        s.pos.mad(source.position, source.direction, s.t);
        s.view = view_factor(obs, s.pos, obs.range);
        if (s.view <= 0.f)
            continue;
        Fvector to_eye;
        to_eye.sub(obs.eye, s.pos);
        const float d = to_eye.magnitude();
        if (d < EPS_L)
            continue;
        to_eye.div(d);
        // Henyey-Greenstein, normalised to 90 degrees; the lamp's own forward glare is capped
        const float g = 0.7f;
        float cos_theta = source.direction.dotproduct(to_eye);
        clamp(cos_theta, -1.f, 1.f);
        const float hg = (1.f - g * g) / powf(1.f + g * g - 2.f * g * cos_theta, 1.5f);
        const float hg90 = (1.f - g * g) / powf(1.f + g * g, 1.5f);
        const float hg_norm = _min(hg / hg90, 20.f);
        const float e_k = source.intensity * attenuation(s.t, source.range);
        s.l = sigma * e_k * hg_norm * 2.f * s.t * tan_a;
        s.bound = ramp(s.l / t.E0, t.C_lo, t.C_hi) * s.view * fog_transmission(d);
        if (s.bound < t.stream_floor)
            continue;

        // keep the MAX_PICK best, sorted by bound
        u32 pos = num;
        while (pos > 0 && picked[pos - 1].bound < s.bound)
            --pos;
        if (pos >= MAX_PICK)
            continue;
        const u32 last = _min(num, u32(MAX_PICK - 1));
        for (u32 i = last; i > pos; --i)
            picked[i] = picked[i - 1];
        picked[pos] = s;
        num = _min(num + 1, u32(MAX_PICK));
    }
    if (!num)
        return;

    SFlashlightStats& stats = Level().flashlight_sources().frame();
    const float l_adapt = adaptation(obs, source);
    float nearest_t = flt_max;
    for (u32 i = 0; i < num; ++i)
    {
        const SSample& s = picked[i];
        const float e_amb = Level().light_environment().ambient(s.pos, nullptr, &source);
        const float c_k = s.l / (e_amb + t.E0);
        const float bound = ramp(c_k, t.C_lo, t.C_hi) * ramp((s.l + e_amb) / (l_adapt + t.E0), t.R_lo, t.R_hi) *
                            fog_transmission(obs.eye.distance_to(s.pos)) * s.view;
        if (bound < t.stream_floor)
            continue;
        if (!take_ray_budget(stats))
        {
            out.signal = _max(out.signal, previous.signal * 0.8f);
            break;
        }
        ++stats.los_rays_beam;
        const float los = line_of_sight(obs, s.pos, source.owner_id, source.item_id);
        if (g_ai_flashlight_debug & 4)
            Level().flashlight_sources().note_debug_ray(obs.eye, s.pos, los > 0.f ? color_xrgb(80, 160, 255) : color_xrgb(255, 0, 0));
        const float sig = bound * los;
        if (sig <= 0.f)
            continue;
        out.signal = _max(out.signal, sig);
        if (s.t < nearest_t)
        {
            // the visible sample nearest the lamp
            nearest_t = s.t;
            out.position = s.pos;
            out.stimulus = s.pos;
            out.contrast = c_k;
        }
    }
}

//////////////////////////////////////////////////////////////////////////
// awareness
//////////////////////////////////////////////////////////////////////////
void CFlashlightMemoryManager::update_awareness(const SObserver& obs, SSourceState& state,
                                                const SChannelResult (&res)[ch_count], bool danger,
                                                const CFlashlightSource* source)
{
    const STuning& t = tuning();
    const float gain[ch_count] = {t.gain_lamp, t.gain_beam, t.gain_spot};
    const float state_mult = danger ? t.danger_mult : 1.f;

    int crossed = -1; // strongest channel that crossed the threshold
    for (u32 c = 0; c < ch_count; ++c)
    {
        SChannelState& cs = state.ch[c];
        const float before = cs.awareness;
        cs.signal = res[c].signal;
        if (res[c].signal > 0.f)
        {
            cs.contrast = res[c].contrast;
            cs.position = res[c].position;
            cs.stimulus = res[c].stimulus;
        }
        const float grow = gain[c] * res[c].signal * m_gain_mult * m_channel_mult[c] * state_mult;
        cs.awareness = clampr(before + obs.dt * (grow - t.decay), 0.f, t.A_max);

        if (before < m_threshold && cs.awareness >= m_threshold)
        {
            if (crossed < 0 || cs.signal > state.ch[crossed].signal)
                crossed = int(c);
        }
    }

    // re-arm: every channel low and the cooldown over
    if (!state.armed)
    {
        bool low = true;
        for (u32 c = 0; c < ch_count; ++c)
            low = low && state.ch[c].awareness < t.rearm;
        if (low && obs.now_ms - state.last_event_ms >= t.cooldown_ms)
            state.armed = true;
    }

    if (crossed >= 0 && state.armed)
    {
        state.armed = false;
        state.last_event_ms = obs.now_ms;

        SChannelState& cs = state.ch[crossed];
        if (crossed == ch_spot && source && res[crossed].has_ray_dir)
            cs.position = back_trace(obs, *source, res[crossed].stimulus, res[crossed].ray_dir);
        SEvent e;
        e.item_id = state.item_id;
        e.owner_id = state.owner_id;
        e.kind = EChannel(crossed);
        e.signal = cs.signal;
        e.awareness = cs.awareness;
        e.contrast = cs.contrast;
        e.position = cs.position;
        e.stimulus = cs.stimulus;
        e.distance = obs.eye.distance_to(cs.stimulus);
        m_events.push_back(e);
    }
}

//////////////////////////////////////////////////////////////////////////
// update
//////////////////////////////////////////////////////////////////////////
void CFlashlightMemoryManager::update(float time_delta)
{
    PROF_EVENT("CFlashlightMemoryManager::update", PROF_CAT(AI));

    CFlashlightSourceRegistry* registry = Level().flashlight_sources_ptr();
    const bool active = registry && Level().light_environment_ptr() && g_ai_flashlight_perception && m_enabled &&
                        m_object && m_object->g_Alive() && m_object->memory().visual().enabled();
    if (!active)
    {
        if (!m_states.empty())
            reinit();
        return;
    }

    CTimer timer;
    timer.Start();
    SFlashlightStats& stats = registry->frame();

    SObserver obs;
    float range;
    if (!m_object->memory().visual().eye_pose(obs.eye, obs.dir, range, obs.fov))
        return;
    obs.range = range;
    obs.danger = m_object->memory().visual().in_danger_state();
    obs.dt = clampr(time_delta, 0.f, 1.f);
    obs.now_ms = Device.dwTimeGlobal;
    ++stats.observers;

    for (SSourceState& s : m_states)
        s.seen = false;
    m_owner_signals.clear();
    m_stream.clear();

    for (const CFlashlightSource* source : registry->sources())
    {
        if (source->owner_id == m_object->ID())
            continue; // never perceives its own light
        CEntityAlive* owner = smart_cast<CEntityAlive*>(Level().Objects.net_Find(source->owner_id));
        if (!owner || !owner->g_Alive())
            continue;
        if (!pair_allowed(*source, owner))
        {
            ++stats.pairs_filtered;
            continue;
        }

        SSourceState& state = state_for(*source);
        state.seen = true;

        ++stats.pairs;
        SChannelResult res[ch_count];
        m_pair_priority = state.starved;
        m_pair_starved = false;
        evaluate_source(obs, *source, res, state);
        state.starved = m_pair_starved;
        if (m_pair_starved)
            ++stats.pairs_starved;
        update_awareness(obs, state, res, obs.danger, source);

        // vision-hook values: max per owner and channel
        SOwnerSignals* os = nullptr;
        for (SOwnerSignals& o : m_owner_signals)
            if (o.owner_id == source->owner_id)
                os = &o;
        if (!os)
        {
            SOwnerSignals fresh;
            fresh.owner_id = source->owner_id;
            for (u32 c = 0; c < ch_count; ++c)
                fresh.signal[c] = 0.f;
            m_owner_signals.push_back(fresh);
            os = &m_owner_signals.back();
        }
        for (u32 c = 0; c < ch_count; ++c)
            os->signal[c] = _max(os->signal[c], res[c].signal);

        if (g_ai_flashlight_stream)
        {
            bool any = false;
            for (u32 c = 0; c < ch_count; ++c)
                any = any || res[c].signal > tuning().stream_floor;
            if (any)
            {
                SStreamEntry e;
                e.item_id = source->item_id;
                e.owner_id = source->owner_id;
                for (u32 c = 0; c < ch_count; ++c)
                    e.signal[c] = res[c].signal;
                m_stream.push_back(e);
            }
        }
    }

    // sources that are gone (or filtered out): awareness decays, the state goes once it is empty and cool
    const STuning& t = tuning();
    for (u32 i = 0; i < m_states.size();)
    {
        SSourceState& s = m_states[i];
        if (!s.seen)
        {
            SChannelResult none[ch_count];
            update_awareness(obs, s, none, obs.danger, nullptr);
            bool empty = true;
            for (u32 c = 0; c < ch_count; ++c)
                empty = empty && s.ch[c].awareness <= 0.f;
            if (empty && obs.now_ms - s.last_event_ms >= t.cooldown_ms)
            {
                m_states.erase(m_states.begin() + i);
                continue;
            }
        }
        ++i;
    }

    stats.ms_observers += timer.GetElapsed_sec() * 1000.f;

    fire_events();
}

//////////////////////////////////////////////////////////////////////////
// Lua
//////////////////////////////////////////////////////////////////////////
// Called after the update loop: Lua may kill, despawn or switch off anything, so everything is re-checked.
void CFlashlightMemoryManager::fire_events()
{
    if (m_events.empty() && m_stream.empty())
        return;

    // copies: a callback can make this observer update again (or remove links) while we iterate
    xr_vector<SEvent> events;
    events.swap(m_events);
    xr_vector<SStreamEntry> stream;
    stream.swap(m_stream);

    SFlashlightStats& stats = Level().flashlight_sources().frame();
    const u16 observer_id = m_object->ID();

    for (const SEvent& e : events)
    {
        ++stats.events;
        if (g_ai_flashlight_debug & 1)
            Msg("flashlight perception: %s noticed the %s of item %u (owner %u), signal %.2f, awareness %.2f, contrast %.2f, %.1f m",
                m_object->cName().c_str(), channel_name(e.kind), u32(e.item_id), u32(e.owner_id), e.signal,
                e.awareness, e.contrast, e.distance);

        ::luabind::functor<void> funct;
        if (!ai().script_engine().functor("_G.CCustomMonster__OnFlashlightSpotted", funct))
            continue;

        CObject* observer_obj = Level().Objects.net_Find(observer_id);
        if (observer_obj != m_object || m_object->getDestroy() || !m_object->g_Alive())
            return; // this manager is going away
        CGameObject* owner = find_game_object(e.owner_id);
        CGameObject* item = find_game_object(e.item_id);
        CScriptGameObject* lua_npc = m_object->lua_game_object();
        if (!owner || !item || owner->getDestroy() || item->getDestroy() || !lua_npc)
            continue;

        ::luabind::object info = ::luabind::newtable(ai().script_engine().lua());
        info["kind"] = channel_name(e.kind);
        info["signal"] = e.signal;
        info["awareness"] = e.awareness;
        info["position"] = e.position;
        info["stimulus_position"] = e.stimulus;
        info["distance"] = e.distance;
        info["contrast"] = e.contrast;
        info["owner_id"] = e.owner_id;
        info["item_id"] = e.item_id;

        funct(lua_npc, owner->lua_game_object(), item->lua_game_object(), info);
    }

    for (const SStreamEntry& e : stream)
    {
        ::luabind::functor<void> funct;
        if (!ai().script_engine().functor("_G.CCustomMonster__OnFlashlightSeen", funct))
            break;

        CObject* observer_obj = Level().Objects.net_Find(observer_id);
        if (observer_obj != m_object || m_object->getDestroy() || !m_object->g_Alive())
            return;
        CGameObject* owner = find_game_object(e.owner_id);
        CGameObject* item = find_game_object(e.item_id);
        CScriptGameObject* lua_npc = m_object->lua_game_object();
        if (!owner || !item || owner->getDestroy() || item->getDestroy() || !lua_npc)
            continue;

        ++stats.stream_calls;
        funct(lua_npc, owner->lua_game_object(), item->lua_game_object(), e.signal[ch_lamp], e.signal[ch_beam],
              e.signal[ch_spot]);
    }
}
