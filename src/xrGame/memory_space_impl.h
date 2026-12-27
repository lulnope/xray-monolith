////////////////////////////////////////////////////////////////////////////
//	Module 		: memory_space_impl.h
//	Created 	: 25.05.2004
//  Modified 	: 25.05.2004
//	Author		: Dmitriy Iassenev
//	Description : Memory space implementation
////////////////////////////////////////////////////////////////////////////

#pragma once

#include "memory_space.h"
#include "gameobject.h"
#include "level.h"
#include "ai_space.h"
#include "ai_object_location.h"
#include "level_graph.h"

template <typename T>
IC SRotation CObjectParams<T>::orientation(const T* object) const
{
    Fvector t;
    object->XFORM().getHPB(t.x, t.y, t.z);
    return (SRotation(t.x, t.y, 0.f));
}

template <typename T>
IC void CObjectParams<T>::fill(const T* game_object)
{
#ifdef USE_ORIENTATION
    m_orientation = game_object ? orientation(game_object) : SRotation(0.f, 0.f, 0.f);
#endif

    m_level_vertex_id = game_object ? game_object->ai_location().level_vertex_id() : u32(-1);
    //	if (game_object && ai().get_level_graph() && ai().level_graph().valid_vertex_id(m_level_vertex_id) && !ai().level_graph().inside(m_level_vertex_id,game_object->Position())) {
    //		m_position			= ai().level_graph().vertex_position(m_level_vertex_id);
    //		m_position.y		= game_object->Position().y;
    //		return;
    //	}

    if (game_object)
    {
        game_object->Center(m_position);
        m_position.set(game_object->Position().x, m_position.y, game_object->Position().z);
    }
    else
        m_position = Fvector().set(0.f, 0.f, 0.f);
}

template <typename T>
IC CMemoryObject<T>::CMemoryObject()
{
    m_squad_mask.one();
    m_object = 0;
}

template <typename T>
IC bool CMemoryObject<T>::operator==(u16 id) const
{
    return (object_id(m_object) == id);
}

template <typename T>
IC void CMemoryObject<T>::fill(const T* game_object, const T* self, const squad_mask_type& mask)
{
#ifdef USE_UPDATE_COUNT
    ++m_update_count;
#endif
#ifdef USE_LAST_GAME_TIME
    m_last_game_time = m_game_time;
#endif
#ifdef USE_LAST_LEVEL_TIME
    m_last_level_time = m_level_time;
#endif
#ifdef USE_GAME_TIME
    m_game_time = Level().GetGameTime();
#endif
#ifdef USE_LEVEL_TIME
    m_level_time = Device.dwTimeGlobal;
#endif
    m_object = game_object;
    m_object_params.fill(game_object);
    m_self_params.fill(self);
    m_squad_mask.assign(mask);
    SMemoryObject::fill();
}

template <typename T>
IC SMemberMemory CMemoryObject<T>::shared() const
{
    SMemberMemory result;
    result.m_level_time = m_level_time;
    result.m_last_level_time = m_last_level_time;
    result.m_object_params = m_object_params;
    result.m_self_params = m_self_params;
    return (result);
}

template <typename T>
IC void CMemoryObject<T>::shared(const SMemberMemory& value)
{
    m_level_time = value.m_level_time;
    m_last_level_time = value.m_last_level_time;
    static_cast<SObjectParams&>(m_object_params) = value.m_object_params;
    static_cast<SObjectParams&>(m_self_params) = value.m_self_params;
}

IC u32 member_index(squad_mask_type member)
{
    u32 result = 0;
    for (; member > 1; member >>= 1)
        ++result;
    return (result);
}

template <typename T>
IC SMemberMemory CMemoryObject<T>::own(const squad_mask_type& member) const
{
    if (member != squad_mask_type(-1))
    {
        const u32 index = member_index(member);
        if ((index < m_members.size()) && m_members[index].m_level_time)
            return (m_members[index]);
    }

    return (shared());
}

template <typename T>
IC void CMemoryObject<T>::own(const squad_mask_type& members, const SMemberMemory& value)
{
    u32 index = 0;
    for (squad_mask_type mask = members; mask; mask >>= 1, ++index)
    {
        if (!(mask & 1))
            continue;

        if (index >= m_members.size())
            m_members.resize(index + 1);

        m_members[index] = value;
    }
}

template <typename T>
IC void CMemoryObject<T>::noticed(const squad_mask_type& members)
{
    SMemberMemory value = shared();
    u32 index = 0;
    for (squad_mask_type mask = members; mask; mask >>= 1, ++index)
    {
        if (!(mask & 1))
            continue;

        value.m_last_level_time = (index < m_members.size()) ? m_members[index].m_level_time : 0;
        own(squad_mask_type(1) << index, value);
    }
}

template <typename T>
IC void CMemoryObject<T>::adopt(const squad_mask_type& member)
{
    const u32 index = member_index(member);
    if ((index >= m_members.size()) || !m_members[index].m_level_time)
        own(member, shared());
}

template <typename T>
IC void CMemoryObject<T>::share(const squad_mask_type& from, const squad_mask_type& to)
{
    const squad_mask_type source = from & m_squad_mask.get();
    SMemberMemory newest;
    for (u32 i = 0, n = m_members.size(); i < n; ++i)
        if ((source & (squad_mask_type(1) << i)) && (newest.m_level_time < m_members[i].m_level_time))
            newest = m_members[i];

    if (!newest.m_level_time)
        newest = shared();

    u32 index = 0;
    for (squad_mask_type mask = to; mask; mask >>= 1, ++index)
        if ((mask & 1) && ((index >= m_members.size()) || (m_members[index].m_level_time < newest.m_level_time)))
            own(squad_mask_type(1) << index, newest);
}

template <typename T>
IC void CMemoryObject<T>::forget(const squad_mask_type& member)
{
    const u32 index = member_index(member);
    if (index < m_members.size())
        m_members.erase(m_members.begin() + index);
}

template <typename T>
IC u16 object_id(const T* object)
{
    return (object ? u16(object->ID()) : u16(0xffff));
}
