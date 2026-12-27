# Items created inside a monster

What the branch `port-fix/monster-inventory-alife` changes, and what it doesn't.

---

## The problem

A script can create an item with another object as its parent, for example with `alife():create(section, position,
level_vertex_id, game_vertex_id, parent_id)`. When the parent is online, the server decides in
`game_sv_Single::OnCreate` (`src/xrGame/game_sv_single.cpp`) whether the new item is registered in A-Life, the
simulation that is written into saves.

Only traders (NPCs and the actor count as such) and inventory boxes were accepted as parents. For any other parent,
monsters included, the item got `m_bALifeControl = false`. It existed for the moment, but A-Life didn't know it, and
it was gone after a save and load.

## The change

A parent of the class `CSE_ALifeMonsterBase` is accepted too, so the item is registered in A-Life like an item in an
NPC or in a box.

The change is based on OGSR commit bf30e50c6, which accepts every `CSE_ALifeMonsterAbstract`. This branch is stricter
on purpose: `CSE_ALifeMonsterBase` takes its children along when it goes online and offline, the other monster classes
don't.

| | Before | After |
|---|---|---|
| A-Life knows the item | no | yes |
| After a save and load | gone | still there |
| The monster goes offline and online again | lost | kept |
| The monster dies, then save and load | lost | kept |
| The monster is released | - | the item is released with it |

## What it doesn't do

**It doesn't give monsters an inventory.** `CBaseMonster` isn't a `CInventoryOwner` and doesn't handle
`GE_OWNERSHIP_TAKE`. On the server the item belongs to the monster, but on the client it has no parent and lies in the
world, as it did before the change.

**The item probably can't be picked up.** `xrServer::Process_event_ownership` ignores a request to take an item that
already has a parent (`if (0xffff != e_entity->ID_Parent) return;`). This comes from reading the code and wasn't tried
in the game.

So an item that used to disappear with the next load now stays for as long as the monster exists. A script that
creates items in monsters again and again adds to the save each time.

## For scripts

To give the player loot from a monster, don't create it with the monster as parent. Create it without a parent next to
the monster, or put it into an inventory box.

## Tests

A scenario created three items in an online monster. Without the change A-Life knew none of them, and they were gone
after a save and load. With it, all three were known, and stayed through a save and load, the monster going offline and
online, and its death followed by another save and load. There were never more than three.

These tests ran before the branch was rebased onto the `dev` of 2026-12-27 (`b2eb645d1`). It wasn't built or tested
again after that.
