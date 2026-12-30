#pragma once

// NPC flashlight perception: light sources.
//
// CFlashlightSourceRegistry (one per level, main thread only) holds every switched-on flashlight that perception
// may care about (CTorch of the actor or of an NPC, CFlashlight of the actor). CTorch / CFlashlight write their
// beam pose into it every UpdateCL. CFlashlightBeamSampler shoots a few rays per frame into each beam and stores
// the points it lights on level geometry in a short-lived ring buffer inside the source (SFlashlightHit).
// The observer side (CFlashlightMemoryManager) only reads sources and their hits.

class IRender_Light;

namespace flashlight_perception
{
    // Starting values, see the design (section 7). Step 8 loads overrides from [flashlight_perception].
    struct STuning
    {
        float E0;   // adds to every denominator so a black background does not give infinite contrast
        float C_lo; // contrast ramp
        float C_hi;
        float att_range_factor;  // the renderer attenuates spot and point lights to zero at 0.95 * range
        float hit_pull_back;     // m, a spot is moved this far from the surface toward the lamp
        float inner_cone_factor; // alpha_in = factor * alpha
        u32 hit_lifetime_ms;
        u32 actor_rays_per_frame;   // beam rays per frame for an actor source (one of them is the centre ray)
        u32 npc_rays_per_frame;     // ... for an NPC source
        u32 npc_rays_cap_per_frame; // ... for all NPC sources together, round-robin
        u32 pattern_size;           // rays of one full Vogel pattern
        u32 stale_ms;               // a source whose pose was not updated for this long is dropped
        u32 env_cells_per_frame;    // light environment cells built per frame at most
        u32 env_occ_rays_per_frame; // light occlusion rays per frame outside a cell build
        u32 env_dynamic_occ_ttl_ms; // how long an occlusion result of a dynamic light stays valid
        // observer side (CFlashlightMemoryManager), design section 7
        float gain_lamp; // awareness gain per second at signal 1
        float gain_beam;
        float gain_spot;
        float decay; // awareness loss per second
        float A_max;
        float rearm;        // a source re-arms once every channel is below this
        u32 cooldown_ms;    // ... and this long after its last event
        float stream_floor; // the stream reports sources with any signal above this
        float R_lo;         // visibility ramp
        float R_hi;
        float k_glare; // lamp
        float k_side;
        float k_th;
        float d0;            // m
        float lamp_max_dist; // m
        float danger_mult;   // awareness gain while the observer is in its danger vision state
        float k_fog;         // beam in fog or rain (step 6)
        float k_rain;
        float sigma_air;
        float fog_clear; // m: fog_distance of ordinary clear air; only fog denser than this scatters the beam
    };

    STuning& tuning();
    // reads the optional [flashlight_perception] section over the built-in defaults (every STuning field by name,
    // `cooldown` in seconds); called when a level is created
    void load_tuning_config();

    IC float smoothstep(float e0, float e1, float x)
    {
        float t = (e1 != e0) ? clampr((x - e0) / (e1 - e0), 0.f, 1.f) : (x >= e1 ? 1.f : 0.f);
        return t * t * (3.f - 2.f * t);
    }

    // cone(phi) = smoothstep(cos(alpha), cos(alpha_in), cos(phi)); a source wider than a hemisphere is omnidirectional
    IC float cone_factor(float cos_phi, float half_angle)
    {
        if (half_angle >= PI - 0.01f)
            return 1.f;
        const float c_out = _cos(half_angle);
        const float c_in = _cos(half_angle * tuning().inner_cone_factor);
        return smoothstep(c_out, c_in, cos_phi);
    }

    // att(d) = saturate(1 - d^2 / (0.95 R)^2), what the renderer does to dynamic spot and point lights
    IC float attenuation(float d, float range)
    {
        const float r = tuning().att_range_factor * range;
        return (r > EPS) ? clampr(1.f - d * d / (r * r), 0.f, 1.f) : 0.f;
    }

    // ramp(v, lo, hi): 0 at v <= lo, 1 at v >= hi, logarithmic between
    IC float ramp(float v, float lo, float hi)
    {
        if (v <= lo)
            return 0.f;
        return clampr(logf(v / lo) / logf(hi / lo), 0.f, 1.f);
    }

    IC float luma(float r, float g, float b)
    {
        return 0.2126f * r + 0.7152f * g + 0.0722f * b;
    }
}

// A point a beam lights on static level geometry.
struct SFlashlightHit
{
    Fvector position;  // on the surface, pulled back toward the lamp
    Fvector normal;    // faces the lamp
    Fvector ray_dir;   // lamp -> hit, normalised
    float distance;    // lamp -> hit
    float cone_weight; // cone(phi) of the ray inside the beam
    float patch_area;  // m^2 of surface this ray stands for (cone solid angle / pattern size * d^2 / cos)
    float e_torch;     // E_t = I * cone * att(d) * max(0, dot(n, -ray))
    float e_ambient;   // light level at the hit without this source
    float contrast;    // c = ramp(E_t / (E_ambient + E0), C_lo, C_hi), 0..1
    u32 triangle;      // static CFORM triangle id
    u32 time_ms;       // Device.dwTimeGlobal when it was made
};

struct SFlashlightParams
{
    u16 item_id;
    u16 owner_id;
    Fvector position;                   // beam origin
    Fvector direction;                  // beam axis, unit length
    float range;                        // light range, as the renderer sees it
    float half_angle;                   // rad; >= PI for an omnidirectional source
    float intensity;                    // luma of the light colour or the perception_intensity override
    bool is_actor;                      // actor sources are sampled every frame with more rays
    const IRender_Light* own_lights[2]; // the item's own lights, excluded from ambient estimates
};

class CFlashlightSource
{
public:
    enum
    {
        MAX_HITS = 48
    };

    u16 item_id;
    u16 owner_id;
    Fvector position;
    Fvector direction;
    float range;
    float half_angle;
    float intensity;
    bool is_actor;
    const IRender_Light* own_lights[2];

    u32 update_frame; // Device.dwFrame of the last pose update
    u32 update_time;  // Device.dwTimeGlobal of the last pose update

    // beam sampler state
    u32 ray_cursor;
    float pattern_jitter;

public:
    CFlashlightSource();

    void set(const SFlashlightParams& p);
    bool is_own_light(const IRender_Light* L) const
    {
        return L && (L == own_lights[0] || L == own_lights[1]);
    }

    void add_hit(const SFlashlightHit& hit);
    void clear_hits()
    {
        m_hit_head = 0;
        m_hit_num = 0;
    }

    // calls f(const SFlashlightHit&) for every hit younger than lifetime_ms, newest first
    template <typename F>
    u32 for_each_hit(u32 now_ms, u32 lifetime_ms, F&& f) const
    {
        u32 n = 0;
        for (u32 i = 0; i < m_hit_num; ++i)
        {
            const SFlashlightHit& h = m_hits[(m_hit_head + MAX_HITS - 1 - i) % MAX_HITS];
            if (now_ms - h.time_ms > lifetime_ms)
                break; // ring is ordered by time
            f(h);
            ++n;
        }
        return n;
    }

private:
    SFlashlightHit m_hits[MAX_HITS];
    u32 m_hit_head; // next slot to write
    u32 m_hit_num;
};

// Counters of the last finished frame (plus the one being filled). Later steps add to `frame()`.
struct SFlashlightStats
{
    u32 sources;
    u32 sources_actor;
    u32 hits_alive;
    u32 beam_rays;         // beam sampler rays
    u32 beam_rays_static;  // ... that hit level geometry
    u32 beam_rays_blocked; // ... blocked by a dynamic object
    u32 beam_rays_open;    // ... that hit nothing within range
    u32 los_rays_lamp;     // observer line-of-sight rays by channel
    u32 los_rays_spot;
    u32 los_rays_beam;
    u32 los_rays_backtrace; // back-trace rays of spot events (not budgeted)
    u32 budget_overruns;
    u32 events;
    u32 observers;      // observer updates
    u32 pairs;          // (observer, source) pairs evaluated
    u32 pairs_filtered; // pairs skipped by ai_flashlight_pair_filter
    u32 pairs_starved;  // pairs that missed rays because the budget ran out (they get priority next time)
    u32 stream_calls;
    u32 env_queries;
    u32 env_cache_hits;
    u32 env_cache_misses;
    u32 env_cells_built;
    u32 env_rays;
    float ms_sources; // main-thread time of the registry update (beam sampling)
    float ms_environment;
    float ms_observers;
};

class CFlashlightBeamSampler
{
public:
    // shoots num_rays rays into the beam of s and stores the static hits; returns the number of rays cast
    u32 sample(CFlashlightSource& s, u32 num_rays, u32 now_ms, SFlashlightStats& stats);
};

class CFlashlightSourceRegistry
{
public:
    CFlashlightSourceRegistry();
    ~CFlashlightSourceRegistry();

    // called by the light items every UpdateCL while they are on; creates the source when it is new.
    // A dead or missing owner removes the source instead.
    void update_source(const SFlashlightParams& p);
    void remove_source(u16 item_id);
    void clear();

    const xr_vector<CFlashlightSource*>& sources() const
    {
        return m_sources;
    }
    const CFlashlightSource* find(u16 item_id) const;

    // once per frame, after the objects were updated (CLevel::OnFrame): drops stale sources, samples beams
    void on_frame();
    // draws sources and hits when ai_flashlight_debug has bit 2; called from CLevel::OnRender.
    // Returns true when it drew something (the caller flushes the debug renderer).
    bool render_debug();
    // an observer ray for ai_flashlight_debug bit 4 (drawn for a short while by render_debug)
    void note_debug_ray(const Fvector& from, const Fvector& to, u32 color);

    CFlashlightBeamSampler& beam_sampler()
    {
        return m_sampler;
    }

    SFlashlightStats& frame()
    {
        return m_frame;
    } // being filled
    const SFlashlightStats& last_frame() const
    {
        return m_last;
    } // finished one
    void print_stats() const;

    static bool owner_valid(u16 owner_id);

private:
    xr_vector<CFlashlightSource*> m_sources;
    CFlashlightBeamSampler m_sampler;
    u32 m_npc_cursor;
    SFlashlightStats m_frame;
    SFlashlightStats m_last;
    u32 m_next_stats_log;
    struct SDebugRay
    {
        Fvector from;
        Fvector to;
        u32 color;
        u32 time_ms;
    };
    SDebugRay m_debug_rays[64];
    u32 m_debug_ray_head;
};

// ai_* console variables of the flashlight perception (console_commands.cpp)
extern int g_ai_flashlight_perception;    // master switch
extern int g_ai_flashlight_debug;         // 1 log events, 2 draw sources and hits, 4 draw observer rays, 8 log stats once per second
extern int g_ai_flashlight_deterministic; // fixed sampling pattern, no jitter
extern int g_ai_flashlight_ray_budget;    // observer line-of-sight rays per frame, all observers together
extern int g_ai_flashlight_stream;        // continuous *_on_flashlight_seen callbacks
extern int g_ai_flashlight_pair_filter;   // 0 all pairs, 1 skip same squad and friends, 2 enemies only
