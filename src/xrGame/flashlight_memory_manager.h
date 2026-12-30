#pragma once

// NPC flashlight perception: the observer side.
//
// One CFlashlightMemoryManager per creature with vision, owned by CMemoryManager (memory().flashlight()). Every
// update, before the visual memory, it looks at each lit flashlight of the level (CFlashlightSourceRegistry) and
// scores how well this creature perceives it through up to three channels:
//   lamp: the lens / glare, seen from inside the beam cone with a clear line of sight (implemented)
//   spot: the patch the beam lights on level geometry (step 5)
//   beam: the shaft of light scattered by fog or rain (step 6)
// A channel's signal S (0..1) feeds an awareness A per (source, channel). When A crosses the threshold the creature
// gets one Lua event (npc_on_flashlight_spotted / monster_on_flashlight_spotted); an optional stream reports every
// update (npc_on_flashlight_seen). The engine does not react itself: Lua decides what the creature does.
//
// Adding a channel: write an evaluate_<channel>(ctx, source, SChannelResult&) next to evaluate_lamp and call it from
// evaluate_source(); everything after (awareness, events, stream, getters, vision-hook values) is generic.
// Main thread only.

#include "../xrCDB/xr_collide_defs.h"

class CCustomMonster;
class CObject;
class CEntityAlive;
class CFlashlightSource;
class CFlashlightSourceRegistry;
struct SFlashlightStats;

class CFlashlightMemoryManager
{
public:
    enum EChannel
    {
        ch_lamp = 0,
        ch_beam,
        ch_spot,
        ch_count
    };

    static LPCSTR channel_name(EChannel c);

    // what one channel reported for one source in one update
    struct SChannelResult
    {
        float signal;     // S, 0..1
        float contrast;   // raw contrast ratio of the stimulus, before the ramps
        Fvector position; // where the observer should look or go
        Fvector stimulus; // what it actually saw
        Fvector ray_dir;  // spot: lamp -> stimulus direction of the best hit, for the back-trace
        bool has_ray_dir;
        SChannelResult() : signal(0.f), contrast(0.f), has_ray_dir(false)
        {
            position.set(0.f, 0.f, 0.f);
            stimulus.set(0.f, 0.f, 0.f);
            ray_dir.set(0.f, 0.f, 0.f);
        }
    };

    // state per (source, channel)
    struct SChannelState
    {
        float signal;
        float awareness;
        float contrast;
        Fvector position;
        Fvector stimulus;
        Fvector ray_dir;
        bool has_ray_dir;
    };

    // state per source the observer has met
    struct SSourceState
    {
        u16 item_id;
        u16 owner_id;
        bool armed;   // may fire its threshold event
        bool seen;    // the source existed in the latest update
        bool starved; // the last evaluation ran out of ray budget: priority next time
        u32 last_event_ms;
        SChannelState ch[ch_count];
    };

    // the vision-hook values: max signal per channel over one owner's sources
    struct SOwnerSignals
    {
        u16 owner_id;
        float signal[ch_count];
    };

    // the observer's eye for one update
    struct SObserver
    {
        Fvector eye;
        Fvector dir;
        float fov;   // rad, full angle
        float range; // m, the eye's view distance
        bool danger;
        float dt; // s
        u32 now_ms;
    };

public:
    explicit CFlashlightMemoryManager(CCustomMonster* object);

    void reinit();
    void reload(LPCSTR section); // optional creature keys: flashlight_perception, flashlight_gain_mult, ...
    void update(float time_delta);
    void remove_links(CObject* object);

    // getters (Lua: npc:flashlight_awareness, npc:flashlight_signals)
    static const u16 any_owner = u16(-1);
    float awareness(u16 owner_id = any_owner) const;          // max A over channels and sources
    bool signals(u16 owner_id, float (&out)[ch_count]) const; // current S per channel; false when none
    bool enabled() const
    {
        return m_enabled;
    }

private:
    struct SEvent
    {
        u16 item_id;
        u16 owner_id;
        EChannel kind;
        float signal;
        float awareness;
        float contrast;
        Fvector position;
        Fvector stimulus;
        float distance;
    };

    struct SStreamEntry
    {
        u16 item_id;
        u16 owner_id;
        float signal[ch_count];
    };

private:
    bool pair_allowed(const CFlashlightSource& source, CEntityAlive* owner) const;
    SSourceState* find_state(u16 item_id);
    SSourceState& state_for(const CFlashlightSource& source);

    // channels; each fills `out` (signal 0 = nothing perceived)
    void evaluate_source(const SObserver& obs, const CFlashlightSource& source, SChannelResult (&out)[ch_count],
                         const SSourceState& previous);
    void evaluate_lamp(const SObserver& obs, const CFlashlightSource& source, SChannelResult& out,
                       const SChannelState& previous);

    void evaluate_spot(const SObserver& obs, const CFlashlightSource& source, SChannelResult& out,
                       const SChannelState& previous);
    void evaluate_beam(const SObserver& obs, const CFlashlightSource& source, SChannelResult& out,
                       const SChannelState& previous);

    // shared helpers
    // the light at the observer's eye without this source (cached for the source being evaluated this frame)
    float adaptation(const SObserver& obs, const CFlashlightSource& source);
    // spot back-trace: from the lit point toward the lamp, the furthest point the observer still sees
    Fvector back_trace(const SObserver& obs, const CFlashlightSource& source, const Fvector& hit, const Fvector& ray_dir);
    float view_factor(const SObserver& obs, const Fvector& x, float max_dist) const;
    bool take_ray_budget(SFlashlightStats& stats);
    // share of light reaching `to` from the eye, through transparent materials; 0 when blocked
    float line_of_sight(const SObserver& obs, const Fvector& to, u16 owner_id, u16 item_id);

    void update_awareness(const SObserver& obs, SSourceState& state, const SChannelResult (&res)[ch_count],
                          bool danger, const CFlashlightSource* source);
    void fire_events();

private:
    CCustomMonster* m_object;
    bool m_enabled;
    float m_gain_mult;
    float m_channel_mult[ch_count];
    float m_threshold;    // awareness that fires the event
    bool m_pair_priority; // the pair being evaluated was starved last time
    bool m_pair_starved;  // ... and ran out of budget again this time

    xr_vector<SSourceState> m_states;
    xr_vector<SOwnerSignals> m_owner_signals;
    xr_vector<SEvent> m_events;
    xr_vector<SStreamEntry> m_stream;
    collide::rq_results m_rq;
    // adaptation cache: one entry, sources are evaluated one after the other
    u16 m_adapt_item;
    u32 m_adapt_frame;
    float m_adapt_value;
};
