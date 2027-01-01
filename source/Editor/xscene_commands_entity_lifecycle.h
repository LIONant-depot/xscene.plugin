#ifndef XSCENE_COMMANDS_ENTITY_LIFECYCLE_H
#define XSCENE_COMMANDS_ENTITY_LIFECYCLE_H
#pragma once

// Create/Delete Entity - phase 4 of the command/undo plan. Replaces
// the Level tree panel's direct calls (ShowCreateMenuItems' "New Entity", DoDeleteEntity) with
// real xundo commands.
//
// CREATE is cheap either direction: Redo makes a bare entity (no components at all, matching
// ShowCreateMenuItems' own existing behavior) and Undo just deletes it again - by xundo's own
// documented stepping contract (xundo_system.h's RewindTo/FastForwardTo always step Undo/Redo ONE AT
// A TIME, even jumping several entries), any later command that added components/children to this
// entity already had ITS OWN Undo run first, in order, before create_entity_cmd's own Undo is ever
// reached - so by then the entity is guaranteed back to bare. Shares delete_entity_cmd's own cascade
// (DeleteSubtreeByPermanentId, below) rather than assuming "always a leaf" for the same reason
// add_component_cmd::Undo (xscene_commands_component_edit.h) doesn't special-case anything either: it
// costs nothing to be correct for the untracked edge case (e.g. a child dragged onto it via the
// tree's own drag-drop, which isn't itself undo-routed yet) instead of merely the common one.
//
// DELETE is the hard direction, and the reason this phase needed a dedicated research pass before any
// code was written (matching phase 2/3's own precedent for anything touching prefab-override or
// cross-entity-reference bookkeeping). A deleted entity's children (xecs::component::children),
// parent (xecs::component::parent), and any xecs::component::entity_reference all hold RAW RUNTIME
// HANDLES - meaningless the instant the entity is destroyed and a new one is created in its place, so
// Phase 2/3's "walk properties as strings" snapshot is NOT safe to reuse verbatim here. Reusing it
// naively would either corrupt these fields or require reinventing xECS's own already-correct
// reference-encoding scheme by hand - a real risk of introducing exactly the kind of subtle bug this
// whole undo system exists to make it easy to avoid.
//
// Instead, this reuses the EXACT machinery real Save/Load already trusts for this:
//   xecs::scene::mgr::SaveEntity / xecs::scene::details::LoadEntity - per-entity read/write, already
//   correctly reference-encoding parent/children/entity_reference fields as permanent-id-relative
//   values (or an external-ref-table index for a cross-scene target) instead of raw handles, and
//   already correctly handling a prefab-instance entity's own overlay (only the OVERRIDDEN data gets
//   written/read, the rest reconstructed from the prefab itself).
//   xecs::persist::details::RemapLoadedEntityReferences - resolves those encoded values back into
//   real handles, per entity, once every entity that might be referenced is registered.
//   xecs::persist::details::ApplyPrefabInstancePropertyOverrides - reapplies a prefab instance's own
//   recorded property overrides, which needs to run AFTER every reference is resolved (a non-empty
//   m_MemberPath override needs a real children.m_List to walk - see LoadEntity's own comment for why
//   doing this any earlier crashed, confirmed already hit once this session).
//
// The one wrinkle: SaveEntity/LoadEntity always read/write a FIXED path derived from
// (Mgr, SceneGuid, Id) - EntityPath, xecs_scene_inline.h - with no in-memory or alternate-path mode.
// Using the entity's REAL Id for this snapshot would be actively wrong, not just inelegant: SaveScene
// (the real "File > Save") DELETES that exact file the moment it sees this Id marked Deleted
// (xecs_scene_inline.h ~line 429) - so a real Save between Delete and Undo would silently destroy the
// very snapshot Undo needs, and two independent deletes of the same (recreated) Id within one live
// undo history would clobber each other's snapshot at the same shared path. Both are avoided by
// writing to a throwaway SHADOW id (freshly minted via NextFreeEntityId, unique per subtree member,
// per history entry) instead of the entity's real one, then remapping the scene's own maps from
// shadow back to real immediately after loading - see SnapshotSubtree/RestoreSubtree below.
//
// m_PendingChanges (xecs_scene.h) already anticipates exactly this need, by its own doc comment:
// "each concern gets its own delta so undo/redo (whenever it lands) can just apply the exact inverse
// of whatever action it's undoing (a create's undo does m_New -= 1, ... a delete's undo does
// m_Deleted -= 1)" - this file follows that documented contract literally, not a workaround invented
// here. Without it, a real Save after a Delete+Undo round trip would still see the stale Deleted>0
// counter and incorrectly erase the (now very much alive again) entity's real on-disk file.
//
// A second, sharper wrinkle found live (a real crash, not anticipated by the reasoning above):
// SaveEntity itself unconditionally re-registers the scene's OWN identity maps at the end of its own
// body (xecs_scene_inline.h ~line 660: `Scene.m_LocalToRuntime[Id] = Entity; Scene.m_RuntimeToLocal
// [Entity.m_Value] = Id;`), using WHATEVER Id it was called with - correct behavior for a REAL save
// (defensively keeps the maps in sync with whatever's actually live), but calling it with a throwaway
// ShadowId re-points Scene.m_RuntimeToLocal[Entity.m_Value] AWAY from the entity's real permanent_id
// and onto the shadow one, corrupting the very entity BackupCurrenState is about to hand off to
// Redo()'s own delete - which then can't find it under its real id, silently skips erasing
// m_LocalToRuntime[RealId], and leaves it dangling at a now-destroyed (zombied) entity the moment
// GameMgr.DeleteEntity runs anyway. Symptom, confirmed via a live debugger call stack: an assert
// (`Entry.m_Validation == Entity.m_Validation`) the NEXT time anything (here,
// RenderEntityPropertiesPanel) resolved that dangling id - not inside this file's own code at all,
// which is what made it worth recording this precisely. Fixed by having Walk() (below) immediately
// undo SaveEntity's own side effect for the shadow id right after each call.
#include "plugins/xscene.plugin/source/Editor/xscene_command_context.h"
#include "plugins/xscene.plugin/source/Editor/xscene_commands_component_edit.h"

namespace xscene::commands
{
    // Shared by delete_entity_cmd::Redo and create_entity_cmd::Undo (see this file's own top comment
    // for why undo-of-create reuses the real cascade instead of a bespoke "just this one" delete).
    // Mirrors the Level tree panel's own DoDeleteEntity exactly, including the selection/
    // multi-select survival cleanup - this command can run from Undo/Redo just as easily as from the
    // context menu that used to be the only caller.
    inline void DeleteSubtreeByPermanentId(scene_context& Ed, xecs::scene::guid SceneGuid, xecs::scene::permanent_id Id) noexcept
    {
        auto* pScene = Ed.World().m_SceneMgr.Find(SceneGuid);
        if (!pScene) return;
        auto It = pScene->m_LocalToRuntime.find(Id);
        if (It == pScene->m_LocalToRuntime.end()) return;

        xscene::DeleteEntitySubtree(Ed.World(), *pScene, SceneGuid, It->second);
        std::printf("[DeleteSubtreeByPermanentId] Id=%llX deleted\n", (unsigned long long)Id); std::fflush(stdout);

        // (scene_context::m_State is a reference: always there)
        {
            auto& State = Ed.m_State;
            if (State.m_SelectedEntityScene == SceneGuid)
            {
                // Hardening beyond "does the id still resolve to SOMETHING": also clear if it resolves
                // to a DIFFERENT live handle than State.m_SelectedEntity itself currently holds (e.g.
                // id reuse, or any future bookkeeping bug of the same shape as the SaveEntity/shadow-id
                // map-corruption case this phase already hit once) - a stale cached handle is exactly
                // what crashed RenderEntityPropertiesPanel before that root cause was found, so this
                // check is deliberately stricter than a bare `.contains()`.
                auto SelIt = pScene->m_LocalToRuntime.find(State.m_SelectedEntityId);
                const bool bStillLive = (SelIt != pScene->m_LocalToRuntime.end()) && (SelIt->second.m_Value == State.m_SelectedEntity.m_Value);
                if (!bStillLive)
                {
                    State.m_SelectedEntityId    = xecs::scene::invalid_permanent_id_v;
                    State.m_SelectedEntity      = {};
                    State.m_SelectedEntityScene = {};
                }
            }
            if (State.m_MultiSelectScene == SceneGuid)
            {
                std::erase_if(State.m_MultiSelectedEntityIds, [&](auto Id2) noexcept { return !pScene->m_LocalToRuntime.contains(Id2); });
                std::erase_if(State.m_MultiSelectOrder, [&](auto Id2) noexcept { return !pScene->m_LocalToRuntime.contains(Id2); });
            }
            State.m_bEntityInspectorDirty = true;
        }
    }


    // Snapshot/restore the containing prefab_instance's override bookkeeping when RootId is a
    // prefab MEMBER (not the PI root). DeleteEntitySubtree → RecordRemovedChildOverride mutates
    // PI.m_HierarchyDiffs and ScrubAndShiftPathsAfterRemovedChild also rewrites sibling
    // m_lComponents MemberPaths — neither lives on the deleted subtree, so the shadow-id
    // SaveEntity walk alone cannot undo them. Same IO shape as make_prefab_variant_cmd's own
    // BackupCurrenState/Undo for m_lComponents + m_HierarchyDiffs (xscene_commands_make_prefab.h).
    // Always writes a bool so Restore can drain the record even when Snapshot early-outs.
    inline void SnapshotContainingPrefabOverrides(scene_context& Ed, xundo::undo_file& File, xecs::scene::guid SceneGuid, xecs::scene::permanent_id RootId) noexcept
    {
        xecs::editor::prefab_instance* pPI = nullptr;
        xecs::scene::permanent_id      PIRootId = xecs::scene::invalid_permanent_id_v;
        if (auto* pScene = Ed.World().m_SceneMgr.Find(SceneGuid); pScene && pScene->m_LocalToRuntime.contains(RootId))
        {
            auto Ctx = xscene::FindContainingPrefabInstance(Ed.World(), pScene->m_LocalToRuntime.at(RootId));
            // MemberPath empty ⇒ RootId IS the PI root (or not under a PI). RecordRemovedChildOverride
            // no-ops in that case, so there is nothing extra to restore.
            if (Ctx.m_pPI != nullptr && !Ctx.m_Member.empty())
            {
                pPI = Ctx.m_pPI;
                if (auto It = pScene->m_RuntimeToLocal.find(Ctx.m_RootEntity.m_Value); It != pScene->m_RuntimeToLocal.end())
                    PIRootId = It->second;
            }
        }

        File.Write(pPI != nullptr && PIRootId != xecs::scene::invalid_permanent_id_v);
        if (!pPI || PIRootId == xecs::scene::invalid_permanent_id_v) return;

        File.Write(PIRootId);

        File.Write(static_cast<std::uint32_t>(pPI->m_lComponents.size()));
        for (auto& C : pPI->m_lComponents)
        {
            File.Write(C.m_ComponentTypeGuid);
            File.Write(static_cast<std::uint32_t>(C.m_Member.size()));
            for (auto P : C.m_Member) File.Write(P);
            File.Write(static_cast<std::uint32_t>(C.m_PropertyOverrides.size()));
            for (auto& O : C.m_PropertyOverrides)
            {
                xeditor::WriteString(File, O.m_PropertyName);
                xeditor::WriteString(File, O.m_PropertyValueAsString);
            }
        }

        File.Write(static_cast<std::uint32_t>(pPI->m_HierarchyDiffs.size()));
        for (auto& H : pPI->m_HierarchyDiffs)
        {
            File.Write(static_cast<std::uint32_t>(H.m_Member.size()));
            for (auto P : H.m_Member) File.Write(P);
            File.Write(H.m_bAdded);
        }
    }

    inline void RestoreContainingPrefabOverrides(scene_context& Ed, xundo::undo_file& File, xecs::scene::guid SceneGuid) noexcept
    {
        bool bHad = false; File.Read(bHad);
        if (!bHad) return;

        xecs::scene::permanent_id PIRootIdVal = 0; File.Read(PIRootIdVal);

        std::vector<xecs::editor::prefab_component_override> OldComponents;
        std::vector<xecs::editor::prefab_hierarchy_diff>     OldHierarchy;

        std::uint32_t CompCount = 0; File.Read(CompCount);
        OldComponents.resize(CompCount);
        for (auto& C : OldComponents)
        {
            File.Read(C.m_ComponentTypeGuid);
            std::uint32_t PathCount = 0; File.Read(PathCount);
            C.m_Member.resize(PathCount);
            for (auto& P : C.m_Member) File.Read(P);
            std::uint32_t OverrideCount = 0; File.Read(OverrideCount);
            C.m_PropertyOverrides.resize(OverrideCount);
            for (auto& O : C.m_PropertyOverrides)
            {
                O.m_PropertyName          = xeditor::ReadString(File);
                O.m_PropertyValueAsString = xeditor::ReadString(File);
            }
        }

        std::uint32_t HierCount = 0; File.Read(HierCount);
        OldHierarchy.resize(HierCount);
        for (auto& H : OldHierarchy)
        {
            std::uint32_t PathCount = 0; File.Read(PathCount);
            H.m_Member.resize(PathCount);
            for (auto& P : H.m_Member) File.Read(P);
            File.Read(H.m_bAdded);
        }

        auto* pScene = Ed.World().m_SceneMgr.Find(SceneGuid);
        if (!pScene) return;
        const auto PIRootId = static_cast<xecs::scene::permanent_id>(PIRootIdVal);
        if (!pScene->m_LocalToRuntime.contains(PIRootId)) return;
        auto Entity = pScene->m_LocalToRuntime.at(PIRootId);
        auto* pPrefabInstance = xlioncore::ComponentOf<xecs::editor::prefab_instance>(xlioncore::Ecs(Ed.World()), Entity);
        if (!pPrefabInstance) return;

        auto& PI = *pPrefabInstance;
        PI.m_lComponents    = std::move(OldComponents);
        PI.m_HierarchyDiffs = std::move(OldHierarchy);
        Ed.World().m_SceneMgr.MarkEntityDirty(SceneGuid, PIRootId);
    }

    // Snapshots RootId's whole live subtree under shadow ids (SaveEntity, per-entity, per this file's
    // own top comment on why raw-handle snapshotting isn't safe here) PLUS its own position (which
    // folder/index, or which parent/child-index) so RestoreSubtreeFromSnapshot can put it back exactly
    // where it was - not just recreate it. Factored out of delete_entity_cmd's own BackupCurrenState
    // (moved verbatim, no behavior change) so make_prefab_cmd (xscene_commands_make_prefab.h) can reuse
    // the exact same proven logic for its own Undo, which needs to restore the ORIGINAL group exactly
    // the same way undoing a delete already has to. Must run BEFORE RootId's subtree is touched -
    // xundo::system::Execute always calls BackupCurrenState before Redo (see set_property_cmd's own
    // comment) - the whole subtree is still live under its REAL ids here, so SaveEntity's own
    // reference-encoding naturally captures sibling/parent references using their real permanent_ids,
    // not the shadow ones minted just below for the disk path itself. Caller is responsible for
    // writing whatever SceneGuid/RootId encoding its own command string args need - this only writes
    // the position + subtree data, since a caller like make_prefab_cmd already knows how it wants to
    // encode Scene (it might not be a plain xecs::scene::guid round trip at all).
    inline void SnapshotSubtreeForRestore(scene_context& Ed, xundo::undo_file& File, xecs::scene::guid SceneGuid, xecs::scene::permanent_id RootId) noexcept
    {
        auto* pScene = Ed.World().m_SceneMgr.Find(SceneGuid);
        if (!pScene || !pScene->m_LocalToRuntime.contains(RootId))
        {
            File.Write(static_cast<std::uint32_t>(xecs::scene::invalid_folder_id_v));
            File.Write(std::uint32_t{ 0 });
            File.Write(xecs::scene::invalid_permanent_id_v);
            File.Write(std::uint32_t{ 0 });
            File.Write(std::uint32_t{ 0 });
            File.Write(false); // no containing-PI override snapshot (matches SnapshotContainingPrefabOverrides)
            return;
        }

        // Root-only - a child entity is never independently a folder member (folders own top-level
        // membership only; see ReparentEntityIntoFolder/DetermineGroupRoot's own comments). Position
        // WITHIN the folder's own m_Entities is captured too (direct user request: "when the undo
        // happens the Entity should be reinserted into the tree in the same place") -
        // ReparentEntityIntoFolder itself always appends, so Undo re-inserts at this index
        // explicitly afterward rather than relying on it.
        {
            const auto FolderId = xscene::FindFolderContaining(*pScene, RootId);
            File.Write(static_cast<std::uint32_t>(FolderId));
            std::uint32_t FolderIndex = 0;
            if (FolderId != xecs::scene::invalid_folder_id_v)
            {
                if (auto FolderIt = std::ranges::find(pScene->m_Folders, FolderId, &xecs::scene::folder::m_Id); FolderIt != pScene->m_Folders.end())
                    if (auto EntIt = std::ranges::find(FolderIt->m_Entities, RootId); EntIt != FolderIt->m_Entities.end())
                        FolderIndex = static_cast<std::uint32_t>(EntIt - FolderIt->m_Entities.begin());
            }
            File.Write(FolderIndex);
        }

        // The root's own PARENT (if any) is, by definition, OUTSIDE the subtree being snapshotted (a
        // parent is never deleted along with just one of its children) - so it's never itself one of
        // the Entries snapshotted below, and its OWN `children` component never gets saved/restored as
        // part of this at all. DeleteEntitySubtree's own top-level step (xscene_prefab_authoring.h) scrubs
        // the root out of THIS parent's children.m_List as a real, separate side effect - Restore must
        // reverse that explicitly, or the restored root would come back with a correct `Parent` field
        // (fixed generically by RemapLoadedEntityReferences, below) yet never actually appear in the
        // tree again, since nothing re-inserts it into its parent's own list. Recorded here as a
        // permanent_id (not a runtime handle - the parent itself is never touched by this snapshot, but
        // ITS live handle could still change for unrelated reasons before Restore runs, e.g. a hot
        // reload). Position WITHIN the parent's own children.m_List is captured too, same "restore to
        // the same place" reasoning as the folder case above.
        {
            xecs::scene::permanent_id RootParentId = xecs::scene::invalid_permanent_id_v;
            std::uint32_t             ChildIndex   = 0;
            auto RootEntity = pScene->m_LocalToRuntime.at(RootId);
            auto& Ecs = xlioncore::Ecs(Ed.World());
            if (auto* pRootParent = Ecs.ParentOf(RootEntity))
            {
                const auto ParentEntity = pRootParent->m_Value;
                if (ParentEntity.isValid())
                {
                    if (auto ParentIt = pScene->m_RuntimeToLocal.find(ParentEntity.m_Value); ParentIt != pScene->m_RuntimeToLocal.end())
                    {
                        RootParentId = ParentIt->second;
                        if (auto* pParentChildren = Ecs.ChildrenOf(ParentEntity))
                        {
                            auto& List = pParentChildren->m_List;
                            if (auto ChildIt = std::ranges::find(List, RootEntity.m_Value, &xecs::component::entity::m_Value); ChildIt != List.end())
                                ChildIndex = static_cast<std::uint32_t>(ChildIt - List.begin());
                        }
                    }
                }
            }
            File.Write(RootParentId);
            File.Write(ChildIndex);
        }

        struct snapshot_entry { xecs::scene::permanent_id m_RealId; xecs::scene::permanent_id m_ShadowId; };
        std::vector<snapshot_entry> Entries;

        std::function<void(xecs::component::entity)> Walk = [&](xecs::component::entity Entity) noexcept
        {
            auto RtIt = pScene->m_RuntimeToLocal.find(Entity.m_Value);
            if (RtIt == pScene->m_RuntimeToLocal.end()) return;
            const auto RealId = RtIt->second;

            const auto ShadowId = xscene::NextFreeEntityId(*pScene);
            xlioncore::Ecs(Ed.World()).SaveSceneEntity(SceneGuid, ShadowId, Entity);

            // SaveEntity itself unconditionally re-registers Scene.m_LocalToRuntime[Id]/
            // m_RuntimeToLocal[Entity.m_Value] using WHATEVER Id it was called with (xecs_scene_
            // inline.h ~line 660) - correct for a real save, but calling it with a throwaway
            // ShadowId just repointed m_RuntimeToLocal[Entity.m_Value] at ShadowId, corrupting this
            // entity's own real registration (confirmed live: caused a dangling m_LocalToRuntime
            // entry once Redo() actually deleted it, crashing the NEXT frame's unrelated render
            // code). Undo that side effect immediately - m_LocalToRuntime[RealId] itself was never
            // touched (SaveEntity only wrote under ShadowId), so only these two lines are needed.
            pScene->m_LocalToRuntime.erase(ShadowId);
            pScene->m_RuntimeToLocal[Entity.m_Value] = RealId;

            Entries.push_back({ RealId, ShadowId });

            if (auto* pChildren = xlioncore::Ecs(Ed.World()).ChildrenOf(Entity))
            {
                // Copy, not reference - matches DeleteEntitySubtree's own pattern (xscene_prefab_authoring.h):
                // SaveEntity below can (in principle) touch pool memory, and iterating a reference into a
                // container that might reallocate underneath the loop is exactly the class of bug
                // dependencies/xECSV2/doc/pool_reallocation_hazard.md already covers.
                auto ChildList = pChildren->m_List;
                for (auto Child : ChildList) Walk(Child);
            }
        };
        Walk(pScene->m_LocalToRuntime.at(RootId));

        File.Write(static_cast<std::uint32_t>(Entries.size()));
        for (auto& E : Entries)
        {
            File.Write(E.m_RealId);
            File.Write(E.m_ShadowId);

            // a member of a prefab instance (prefabs_plan.md, phase 3): which instance, its address, the name it was spawned with
            auto M = pScene->m_InstanceMembers.find(E.m_RealId);
            File.Write(M != pScene->m_InstanceMembers.end());
            if (M == pScene->m_InstanceMembers.end()) continue;
            File.Write(M->second.m_Root);
            File.Write(static_cast<std::uint32_t>(M->second.m_Address.size()));
            for (auto A : M->second.m_Address) File.Write(A);
            xeditor::WriteString(File, M->second.m_Name);
        }

        // AFTER the subtree entries: containing-PI override bookkeeping (see helpers above). Must
        // stay last so RestoreSubtreeFromSnapshot can read it after draining Entries.
        SnapshotContainingPrefabOverrides(Ed, File, SceneGuid, RootId);
    }

    // Counterpart to SnapshotSubtreeForRestore - reads back everything it wrote and restores the whole
    // subtree, including hierarchy, cross-entity references, and prefab-instance overrides, back to
    // its exact original position. Factored out of delete_entity_cmd's own Undo (moved verbatim).
    // pLost (optional): how many of the saved entities could not be read back, in plain words; untouched when all came back.
    inline void RestoreSubtreeFromSnapshot(scene_context& Ed, xundo::undo_file& File, xecs::scene::guid SceneGuid, xecs::scene::permanent_id RootId, std::string* pLost = nullptr) noexcept
    {
        int nLost = 0;
        std::uint32_t FolderVal = 0;     File.Read(FolderVal);
        std::uint32_t FolderIndex = 0;   File.Read(FolderIndex);
        xecs::scene::permanent_id RootParentId = 0;  File.Read(RootParentId);
        std::uint32_t ChildIndex = 0;    File.Read(ChildIndex);
        std::uint32_t Count = 0;         File.Read(Count);

        struct snapshot_entry { xecs::scene::permanent_id m_RealId; xecs::scene::permanent_id m_ShadowId; bool m_bMember = false; xecs::scene::instance_member m_Member; };
        std::vector<snapshot_entry> Entries(Count);
        for (auto& E : Entries)
        {
            File.Read(E.m_RealId);
            File.Read(E.m_ShadowId);
            File.Read(E.m_bMember);
            if (!E.m_bMember) continue;
            File.Read(E.m_Member.m_Root);
            std::uint32_t n = 0; File.Read(n);
            E.m_Member.m_Address.resize(n);
            for (auto& A : E.m_Member.m_Address) File.Read(A);
            E.m_Member.m_Name = xeditor::ReadString(File);
        }
        if (Entries.empty())
        {
            // Still drain the trailing containing-PI record so the undo_file cursor stays aligned
            // for any later steps sharing this file layout.
            RestoreContainingPrefabOverrides(Ed, File, SceneGuid);
            return;
        }

        auto* pScene = Ed.World().m_SceneMgr.Find(SceneGuid);
        if (!pScene)
        {
            RestoreContainingPrefabOverrides(Ed, File, SceneGuid);
            return;
        }

        // Pass 1: load each entity under its own shadow id (the path SnapshotSubtreeForRestore
        // actually wrote to), then immediately remap the scene's own maps from shadow -> real. Must
        // finish for the WHOLE subtree before pass 2 runs for ANY of them - cross-references inside
        // the subtree were captured using REAL ids, so they can only resolve once every sibling is
        // registered under its real id too (see this file's own top comment).
        std::vector<xecs::component::entity> Restored;
        for (auto& E : Entries)
        {
            if (auto Err = xlioncore::Ecs(Ed.World()).LoadSceneEntity(*pScene, E.m_ShadowId); Err)
            {
                if (pLost) *pLost = std::format("{} of the {} entities could not be read back from their saved copies and are NOT back; the others are", ++nLost, Entries.size());
                continue; // a single corrupted/missing snapshot must not take the whole subtree down
            }

            auto ShadowIt = pScene->m_LocalToRuntime.find(E.m_ShadowId);
            if (ShadowIt == pScene->m_LocalToRuntime.end()) continue;
            const auto NewEntity = ShadowIt->second;

            pScene->m_LocalToRuntime.erase(ShadowIt);
            pScene->m_RuntimeToLocal.erase(NewEntity.m_Value);
            pScene->m_LocalToRuntime[E.m_RealId]        = NewEntity;
            pScene->m_RuntimeToLocal[NewEntity.m_Value] = E.m_RealId;
            if (E.m_bMember) pScene->m_InstanceMembers[E.m_RealId] = E.m_Member;

            // Exact inverse of DeleteEntitySubtree's own MarkEntityDeleted for this same id - see
            // this file's own top comment quoting m_PendingChanges' documented undo contract.
            pScene->m_PendingChanges[E.m_RealId].m_Deleted -= 1;

            Restored.push_back(NewEntity);
        }

        // Pass 2: resolve every reference field (parent/children/entity_reference) now that every
        // entity in the subtree is registered under its real id - same resolver shape EnsureLoaded's
        // own real scene-load path uses (xecs_scene_inline.h), reusing the scene's already-populated
        // m_ExternalToRuntime for a cross-scene target rather than rebuilding it.
        for (auto Entity : Restored)
        {
            xlioncore::Ecs(Ed.World()).RemapLoadedEntityReferences(Entity, [&](std::int64_t Encoded) noexcept -> xecs::component::entity
            {
                if (Encoded == 0) return {};
                if (Encoded > 0)
                {
                    auto It = pScene->m_LocalToRuntime.find(static_cast<xecs::scene::permanent_id>(Encoded));
                    return It != pScene->m_LocalToRuntime.end() ? It->second : xecs::component::entity{};
                }
                const auto ExtIndex = static_cast<std::size_t>(-Encoded - 1);
                return ExtIndex < pScene->m_ExternalToRuntime.size() ? pScene->m_ExternalToRuntime[ExtIndex] : xecs::component::entity{};
            });
        }

        // A recipe's file does not hold its root's children, and an entity restored on its own is not in its parent's list: every restored
        // entity joins its parent's children list.
        xlioncore::Ecs(Ed.World()).LinkSceneChildren(*pScene);

        // Pass 3: prefab-instance overrides need every reference resolved first - see LoadEntity's own
        // comment for why doing this any earlier crashed (confirmed already hit once this session, at
        // the real scene-load path this mirrors). An instance's own overrides on itself; the overrides of
        // the instance whose members were restored, on them (a member restored from its file starts from
        // its prefab's values where its instance overrides them).
        std::vector<xecs::scene::permanent_id> Instances;
        for (auto& E : Entries)
        {
            if (E.m_bMember && std::ranges::find(Instances, E.m_Member.m_Root) == Instances.end()) Instances.push_back(E.m_Member.m_Root);
            auto It = pScene->m_LocalToRuntime.find(E.m_RealId);
            if (It == pScene->m_LocalToRuntime.end() || E.m_bMember) continue;
            if (xlioncore::ComponentOf<xecs::editor::prefab_instance>(xlioncore::Ecs(Ed.World()), It->second))
                xlioncore::Ecs(Ed.World()).ApplyPrefabInstancePropertyOverrides(It->second);
        }
        for (auto Root : Instances) xlioncore::Ecs(Ed.World()).ApplyPrefabRecipeToMembers(*pScene, Root);

        // Root-only, matching SnapshotSubtreeForRestore's own root-only capture. ReparentEntityIntoFolder
        // itself always appends at the end, so re-insert at the originally-captured index afterward,
        // matching direct user request: "when the undo happens the Entity should be reinserted into
        // the tree in the same place."
        if (FolderVal != static_cast<std::uint32_t>(xecs::scene::invalid_folder_id_v))
        {
            xscene::ReparentEntityIntoFolder(*pScene, RootId, static_cast<xecs::scene::folder_id>(FolderVal));
            if (auto FolderIt = std::ranges::find(pScene->m_Folders, static_cast<xecs::scene::folder_id>(FolderVal), &xecs::scene::folder::m_Id); FolderIt != pScene->m_Folders.end())
            {
                if (auto EntIt = std::ranges::find(FolderIt->m_Entities, RootId); EntIt != FolderIt->m_Entities.end())
                {
                    FolderIt->m_Entities.erase(EntIt);
                    const auto InsertAt = std::min(static_cast<std::size_t>(FolderIndex), FolderIt->m_Entities.size());
                    FolderIt->m_Entities.insert(FolderIt->m_Entities.begin() + InsertAt, RootId);
                }
            }
        }

        // Reverse DeleteEntitySubtree's own top-level side effect (xscene_prefab_authoring.h): it scrubbed
        // the root out of ITS OWN parent's children.m_List, a component living on a DIFFERENT entity
        // that was never part of this subtree's own snapshot - see SnapshotSubtreeForRestore's own
        // comment on RootParentId for why this can't be handled generically by
        // RemapLoadedEntityReferences (that only fixes the restored root's OWN `Parent` field, pointing
        // up - not the parent's `children` field, pointing back down). Inserted at the originally-
        // captured ChildIndex rather than appended, same "restore to the same place" reasoning as the
        // folder case above.
        if (RootParentId != xecs::scene::invalid_permanent_id_v)
        {
            if (auto ParentIt = pScene->m_LocalToRuntime.find(static_cast<xecs::scene::permanent_id>(RootParentId)); ParentIt != pScene->m_LocalToRuntime.end())
            {
                if (auto* pParentChildren = xlioncore::Ecs(Ed.World()).ChildrenOf(ParentIt->second))
                {
                    if (auto RootIt = pScene->m_LocalToRuntime.find(RootId); RootIt != pScene->m_LocalToRuntime.end())
                    {
                        auto& List = pParentChildren->m_List;
                        if (std::ranges::find(List, RootIt->second.m_Value, &xecs::component::entity::m_Value) == List.end())
                        {
                            const auto InsertAt = std::min(static_cast<std::size_t>(ChildIndex), List.size());
                            List.insert(List.begin() + InsertAt, RootIt->second);
                        }
                        Ed.World().m_SceneMgr.MarkEntityDirty(SceneGuid, static_cast<xecs::scene::permanent_id>(RootParentId));
                    }
                }
            }
        }

        Ed.m_State.m_bEntityInspectorDirty = true;

        // Last: undo RecordRemovedChildOverride / ScrubAndShiftPathsAfterRemovedChild on the
        // containing PI (written last by SnapshotSubtreeForRestore).
        RestoreContainingPrefabOverrides(Ed, File, SceneGuid);
    }

    //================================================================================================
    // CreateEntity - Redo makes a brand-new, bare entity (no components, matching
    // ShowCreateMenuItems' own existing "New Entity" behavior exactly); Undo removes it again.
    //================================================================================================
    struct create_entity_cmd : scene_command
    {
        create_entity_cmd(xundo::system& System, void* pDataBase) noexcept : scene_command(System, "CreateEntity", pDataBase) { RegisterArguments(); }
        const char* getCommandHelp() const noexcept override
        {
            return "Creates a brand-new entity, bare or with the components you name (undoable - deletes it again on Undo). Usage: CreateEntity -Scene hexguid -Id hexid -Folder hexfolder (0 = loose) [-Parent hexid] [-Components Transform,Physics,...]";
        }
        void RegisterArguments() noexcept override
        {
            m_hScene  = m_Parser.addOption("Scene",  "Scene guid, 16 hex digits",                                 true,  1);
            m_hId     = m_Parser.addOption("Id",     "Entity permanent_id, 8 or 16 hex digits, pre-minted by the caller", true,  1);
            m_hFolder = m_Parser.addOption("Folder", "Target folder id, 8 hex digits (0 = loose/none)",           true,  1);
            // NOT required - ShowCreateMenuItems' Scene/Folder-row call sites never pass this at all
            // (only the entity-row "New Entity" does, to create a child). Marking it required broke
            // BOTH of those pre-existing call sites outright: xcmdline::parser::Parse fails the whole
            // command the moment ANY required option has zero args (xcmdline_parser.h ~line 119) -
            // confirmed via direct external review, then verified against the parser's own source
            // before fixing (rather than taking the report at face value).
            m_hParent = m_Parser.addOption("Parent", "Parent entity permanent_id, 8 or 16 hex digits, if creating a child", false, 1);
            m_hComponents = m_Parser.addOption("Components", "Components the new entity starts with: names or type guids, separated by commas", false, 1);
        }

        std::string Redo() noexcept override
        {
            auto SceneArg  = m_Parser.getOptionArgAs<std::string>(m_hScene, 0);
            auto IdArg     = m_Parser.getOptionArgAs<std::string>(m_hId, 0);
            auto FolderArg = m_Parser.getOptionArgAs<std::string>(m_hFolder, 0);
            if (std::holds_alternative<xerr>(SceneArg) || std::holds_alternative<xerr>(IdArg) || std::holds_alternative<xerr>(FolderArg))
                return "CreateEntity: bad arguments";

            const auto SceneGuid = ParseSceneGuid(std::get<std::string>(SceneArg));
            const auto Id        = ParseEntityId(std::get<std::string>(IdArg));
            const auto FolderVal = static_cast<xecs::scene::folder_id>(std::strtoul(std::get<std::string>(FolderArg).c_str(), nullptr, 16));
            if (Id > xecs::scene::max_permanent_id_v) return "CreateEntity: the id does not fit in 63 bits (the top bit is reserved: a negative encoded reference is an external one)";

            // -Parent is genuinely optional (see RegisterArguments' own comment) - absent means "no
            // parent, use Folder instead", not a parse failure.
            auto ParentArg = m_Parser.getOptionArgAs<std::string>(m_hParent, 0);
            const auto ParentId = std::holds_alternative<xerr>(ParentArg)
                ? xecs::scene::invalid_permanent_id_v
                : ParseEntityId(std::get<std::string>(ParentArg));

            // The components it starts with, named by the person: every one has to be known before anything is made.
            std::vector<xecs::component::type::guid> StartWith;
            if (auto ComponentsArg = m_Parser.getOptionArgAs<std::string>(m_hComponents, 0); !std::holds_alternative<xerr>(ComponentsArg))
            {
                const std::string List = std::get<std::string>(ComponentsArg);
                for (std::size_t At = 0; At <= List.size(); )
                {
                    const auto End  = List.find(',', At);
                    const auto Item = List.substr(At, End == std::string::npos ? std::string::npos : End - At);
                    At = End == std::string::npos ? List.size() + 1 : End + 1;
                    if (Item.empty()) continue;
                    const auto Guid = ParseComponentArg(SceneContext(), Item);
                    if (!Guid) return std::format("CreateEntity: unknown component '{}'", Item);
                    if (std::find_if(StartWith.begin(), StartWith.end(), [&](auto G) { return G.m_Value == Guid; }) == StartWith.end()) StartWith.push_back(xecs::component::type::guid{ Guid });
                }
                for (std::size_t i = 0; i < StartWith.size(); ++i)
                    if (const auto With = ComesWith(StartWith[i]); With.m_Value && std::find_if(StartWith.begin(), StartWith.end(), [&](auto G) { return G.m_Value == With.m_Value; }) == StartWith.end()) StartWith.push_back(With);
            }

            auto* pScene = World().m_SceneMgr.Find(SceneGuid);
            if (!pScene) return "CreateEntity: scene not found";
            if (pScene->m_LocalToRuntime.contains(Id)) return "CreateEntity: id already in use";
            if (ParentId != xecs::scene::invalid_permanent_id_v && !pScene->m_LocalToRuntime.contains(ParentId))
                return "CreateEntity: parent not found";

            // made inside the copy of the core the world belongs to, with its components at once and through the build plan (C69: in Play a
            // collider is built as when the game spawns it; added to a live entity later it never would be)
            auto Entity = StartWith.empty() ? xlioncore::CreateEntityOf<>(xlioncore::Ecs(World())) : xlioncore::Ecs(World()).CreateEntityWith(StartWith, nullptr, nullptr);
            pScene->m_LocalToRuntime[Id]              = Entity;
            pScene->m_RuntimeToLocal[Entity.m_Value]  = Id;
            World().m_SceneMgr.MarkEntityNew(SceneGuid, Id);
            // Made again after an Undo: that Undo's own delete left a "deleted" mark (it is right while the entity is gone: a save then
            // takes its file away). Now the entity is back, so the mark goes. Left in, a save read "new and deleted" as "made and deleted
            // before any save", wrote no file, and still listed the entity: after the next open the scene refused to save
            // (found 2026-12-31 with CreateEntity, Undo, Redo, Save).
            if (auto& C = pScene->m_PendingChanges[Id]; C.m_Deleted > 0) C.m_Deleted -= 1;

            if (ParentId != xecs::scene::invalid_permanent_id_v)
            {
                // Give the new entity a `parent` component pointing at ParentId - AddOrRemoveComponents
                // always migrates to a new handle (Phase 3's own MigrateEntityComponents,
                // xscene_commands_component_edit.h, does the caller-responsibility scene-map remap this
                // already needs), so re-resolve everything through it rather than trusting the local
                // `Entity` above afterward.
                const std::array AddParent{ xlioncore::GuidOf<xecs::component::parent>() };
                const auto NewChildEntity = MigrateEntityComponentGuids(SceneContext(), SceneGuid, Id, AddParent, {});
                if (!NewChildEntity.isValid()) return "CreateEntity: failed to attach parent";

                // Ensure the PARENT also has a `children` component - a freshly-authored entity usually
                // doesn't have one yet the first time it gains a child.
                auto ParentEntity = pScene->m_LocalToRuntime.at(ParentId);
                if (!xlioncore::Ecs(World()).ChildrenOf(ParentEntity))
                {
                    const std::array AddChildren{ xlioncore::GuidOf<xecs::component::children>() };
                    ParentEntity = MigrateEntityComponentGuids(SceneContext(), SceneGuid, ParentId, AddChildren, {});
                    if (!ParentEntity.isValid()) return "CreateEntity: failed to attach children to parent";
                }

                // Wire up both sides directly - these two fields are structural ECS bookkeeping, not
                // user-editable data (see DeleteEntitySubtree's own identical direct-pool-access pattern
                // for parent/children, xscene_prefab_authoring.h), so no xproperty round trip needed here.
                xlioncore::Ecs(World()).ParentOf(NewChildEntity)->m_Value = ParentEntity;
                xlioncore::Ecs(World()).ChildrenOf(ParentEntity)->m_List.push_back(NewChildEntity);

                // Under a member of a prefab instance (or its root), it is an entity of the scene added there: it has its own file, and its
                // instance's recipe lists it when it is next refreshed (nothing to record here).

                World().m_SceneMgr.MarkEntityDirty(SceneGuid, ParentId);
            }
            else if (FolderVal != xecs::scene::invalid_folder_id_v)
            {
                xscene::ReparentEntityIntoFolder(*pScene, Id, FolderVal);
            }


            State().m_bEntityInspectorDirty = true;
            return {};
        }

        void BackupCurrenState(xundo::undo_file& File) noexcept override
        {
            // Almost nothing to snapshot - see this file's own top comment (undo of create is a pure
            // inverse, no data to preserve) - EXCEPT one real side effect Redo() has when -Parent is
            // given: it gives the PARENT a `children` component if it didn't already have one
            // (the command/undo known-gaps list's own gap #2). Recorded here, BEFORE Redo runs, since
            // that's the only point "did the parent already have one" is still answerable.
            auto SceneArg  = m_Parser.getOptionArgAs<std::string>(m_hScene, 0);
            auto IdArg     = m_Parser.getOptionArgAs<std::string>(m_hId, 0);
            auto ParentArg = m_Parser.getOptionArgAs<std::string>(m_hParent, 0);

            const std::uint64_t Scene = std::holds_alternative<xerr>(SceneArg) ? 0 : std::strtoull(std::get<std::string>(SceneArg).c_str(), nullptr, 16);
            const xecs::scene::permanent_id Id    = std::holds_alternative<xerr>(IdArg) ? 0 : ParseEntityId(std::get<std::string>(IdArg));
            const xecs::scene::permanent_id ParentId = std::holds_alternative<xerr>(ParentArg) ? xecs::scene::invalid_permanent_id_v : ParseEntityId(std::get<std::string>(ParentArg));

            File.Write(Scene);
            File.Write(Id);
            File.Write(ParentId);

            bool bParentAlreadyHadChildren = true; // harmless default - only consulted when ParentId is valid
            if (ParentId != xecs::scene::invalid_permanent_id_v)
            {
                const auto SceneGuid = xecs::scene::guid{ .m_Instance = { Scene } };
                if (auto* pScene = World().m_SceneMgr.Find(SceneGuid))
                {
                    if (auto It = pScene->m_LocalToRuntime.find(static_cast<xecs::scene::permanent_id>(ParentId)); It != pScene->m_LocalToRuntime.end())
                    {
                        bParentAlreadyHadChildren = xlioncore::Ecs(World()).ChildrenOf(It->second) != nullptr;
                    }
                }
            }
            File.Write(bParentAlreadyHadChildren);
        }

        void Undo(xundo::undo_file& File) noexcept override
        {
            std::uint64_t Scene = 0;    File.Read(Scene);
            xecs::scene::permanent_id Id = 0;       File.Read(Id);
            xecs::scene::permanent_id ParentId = 0; File.Read(ParentId);
            bool bParentAlreadyHadChildren = true; File.Read(bParentAlreadyHadChildren);

            const auto SceneGuid = xecs::scene::guid{ .m_Instance = { Scene } };
            const auto PermId    = static_cast<xecs::scene::permanent_id>(Id);

            DeleteSubtreeByPermanentId(SceneContext(), SceneGuid, PermId);

            // Exact inverse of this command's own Redo() MarkEntityNew call - see this file's own top
            // comment quoting m_PendingChanges' documented undo contract.
                if (auto* pScene = World().m_SceneMgr.Find(SceneGuid))
                    pScene->m_PendingChanges[PermId].m_New -= 1;

            // Gap #2 fix (the command/undo known-gaps list): DeleteSubtreeByPermanentId above already
            // scrubbed this child out of the parent's children.m_List (DeleteEntitySubtree's own
            // existing parent-scrub side effect) - if Redo() had to ADD that children component in the
            // first place (the parent didn't have one before) and the list is now empty, strip the
            // component entirely rather than leaving an empty, untidy one behind.
            if (!bParentAlreadyHadChildren && ParentId != xecs::scene::invalid_permanent_id_v)
            {
                if (auto* pScene = World().m_SceneMgr.Find(SceneGuid))
                {
                    if (auto It = pScene->m_LocalToRuntime.find(static_cast<xecs::scene::permanent_id>(ParentId)); It != pScene->m_LocalToRuntime.end())
                    {
                        if (auto* pParentChildren = xlioncore::Ecs(World()).ChildrenOf(It->second))
                        {
                            const auto& List = pParentChildren->m_List;
                            if (List.empty())
                            {
                                const std::array RemoveChildren{ xlioncore::GuidOf<xecs::component::children>() };
                                MigrateEntityComponentGuids(SceneContext(), SceneGuid, static_cast<xecs::scene::permanent_id>(ParentId), {}, RemoveChildren);
                            }
                        }
                    }
                }
            }
        }

        xcmdline::parser::handle m_hScene, m_hId, m_hFolder, m_hParent, m_hComponents;
    };

    //================================================================================================
    // DeleteEntity - Redo deletes Id and its whole child subtree (DeleteEntitySubtree, same as the
    // pre-existing UI action); Undo restores every entity in that subtree exactly, including
    // hierarchy, cross-entity references, and prefab-instance overrides - see this file's own top
    // comment for the full reasoning behind the shadow-id SaveEntity/LoadEntity approach, and
    // SnapshotSubtreeForRestore/RestoreSubtreeFromSnapshot's own comments (above) for the shared
    // snapshot/restore machinery both this command and make_prefab_cmd (xscene_commands_make_prefab.h)
    // build on.
    //================================================================================================
    struct delete_entity_cmd : scene_command
    {
        delete_entity_cmd(xundo::system& System, void* pDataBase) noexcept : scene_command(System, "DeleteEntity", pDataBase) { RegisterArguments(); }
        const char* getCommandHelp() const noexcept override
        {
            return "Deletes an entity and its whole child subtree (undoable - restores hierarchy, references, prefab overrides, and containing-PI HierarchyDiffs on Undo). Usage: DeleteEntity -Scene hexguid -Id hexid";
        }
        void RegisterArguments() noexcept override
        {
            m_hScene = m_Parser.addOption("Scene", "Scene guid, 16 hex digits",             true, 1);
            m_hId    = m_Parser.addOption("Id",    "Root entity permanent_id, 8 or 16 hex digits", true, 1);
        }

        std::string Redo() noexcept override
        {
            auto SceneArg = m_Parser.getOptionArgAs<std::string>(m_hScene, 0);
            auto IdArg    = m_Parser.getOptionArgAs<std::string>(m_hId, 0);
            if (std::holds_alternative<xerr>(SceneArg) || std::holds_alternative<xerr>(IdArg))
                return "DeleteEntity: bad arguments";

            const auto SceneGuid = ParseSceneGuid(std::get<std::string>(SceneArg));
            const auto Id        = ParseEntityId(std::get<std::string>(IdArg));

            auto* pScene = World().m_SceneMgr.Find(SceneGuid);
            if (!pScene || !pScene->m_LocalToRuntime.contains(Id)) return "DeleteEntity: target not found";

            DeleteSubtreeByPermanentId(SceneContext(), SceneGuid, Id);
            return {};
        }

        // Runs BEFORE Redo() actually deletes anything (xundo::system::Execute always calls
        // BackupCurrenState first - see set_property_cmd's own comment, xscene_commands_property_edit.h,
        // for the confirmed ordering).
        void BackupCurrenState(xundo::undo_file& File) noexcept override
        {
            auto SceneArg = m_Parser.getOptionArgAs<std::string>(m_hScene, 0);
            auto IdArg    = m_Parser.getOptionArgAs<std::string>(m_hId, 0);

            const std::uint64_t Scene = std::holds_alternative<xerr>(SceneArg) ? 0 : std::strtoull(std::get<std::string>(SceneArg).c_str(), nullptr, 16);
            const xecs::scene::permanent_id Id    = std::holds_alternative<xerr>(IdArg) ? 0 : ParseEntityId(std::get<std::string>(IdArg));
            File.Write(Scene);
            File.Write(Id);

            SnapshotSubtreeForRestore(SceneContext(), File, xecs::scene::guid{ .m_Instance = { Scene } }, static_cast<xecs::scene::permanent_id>(Id));
        }

        void Undo(xundo::undo_file& File) noexcept override
        {
            std::uint64_t Scene = 0; File.Read(Scene);
            xecs::scene::permanent_id Id = 0;    File.Read(Id);
            // A Scene that is not open any more: nothing can be put back, and the step says so (it stays the last one)
            if (!SceneContext().World().m_SceneMgr.Find(xecs::scene::guid{ .m_Instance = { Scene } }))
            {
                m_UndoProblem = std::format("the Scene {:016X} is not open any more, so the deleted entity {:X} cannot be put back; nothing was changed", Scene, static_cast<std::uint64_t>(Id));
                return;
            }
            RestoreSubtreeFromSnapshot(SceneContext(), File, xecs::scene::guid{ .m_Instance = { Scene } }, static_cast<xecs::scene::permanent_id>(Id), &m_Receipt);
        }

        xcmdline::parser::handle m_hScene, m_hId;
    };

    //================================================================================================
    // DuplicateEntity - a copy of Id and its whole child subtree, beside it: same parent, same folder
    // (right after it), same components and values, new ids. Built from the machinery DeleteEntity's
    // Undo trusts (see this file's top comment): every member is saved under a throwaway shadow id,
    // loaded again as a new entity, and registered under a NEW id instead of the old one. A reference
    // inside the subtree (a child to its parent, an entity_reference between two members) then points
    // at the copy's member; a reference to something outside stays where it pointed.
    // The copy's root gets -NewId; the other members get the next free ids above it, which is the same
    // on a Redo after an Undo because the scene is then as it was. Undo deletes the copy.
    // Not yet: a single member of a prefab instance by itself (refused in words); between scenes.
    //================================================================================================
    struct duplicate_entity_cmd : scene_command
    {
        duplicate_entity_cmd(xundo::system& System, void* pDataBase) noexcept : scene_command(System, "DuplicateEntity", pDataBase) { RegisterArguments(); }
        const char* getCommandHelp() const noexcept override
        {
            return "Makes a copy of an entity and its whole child subtree beside it: same parent, folder, components and values, new ids (undoable - Undo deletes the copy). Usage: DuplicateEntity -Scene hexguid -Id hexid -NewId hexid";
        }
        void RegisterArguments() noexcept override
        {
            m_hScene = m_Parser.addOption("Scene", "Scene guid, 16 hex digits",                              true, 1);
            m_hId    = m_Parser.addOption("Id",    "The entity to copy, permanent_id, 8 or 16 hex digits",   true, 1);
            m_hNewId = m_Parser.addOption("NewId", "The copy's permanent_id: one that is not in use",        true, 1);
        }

        std::string Redo() noexcept override
        {
            auto SceneArg = m_Parser.getOptionArgAs<std::string>(m_hScene, 0);
            auto IdArg    = m_Parser.getOptionArgAs<std::string>(m_hId, 0);
            auto NewArg   = m_Parser.getOptionArgAs<std::string>(m_hNewId, 0);
            if (std::holds_alternative<xerr>(SceneArg) || std::holds_alternative<xerr>(IdArg) || std::holds_alternative<xerr>(NewArg)) return "DuplicateEntity: bad arguments";
            const auto SceneGuid = ParseSceneGuid(std::get<std::string>(SceneArg));
            const auto Id        = ParseEntityId(std::get<std::string>(IdArg));
            const auto NewId     = ParseEntityId(std::get<std::string>(NewArg));

            auto* pScene = World().m_SceneMgr.Find(SceneGuid);
            if (!pScene || !pScene->m_LocalToRuntime.contains(Id)) return "DuplicateEntity: the entity to copy was not found";
            if (NewId == xecs::scene::invalid_permanent_id_v || pScene->m_LocalToRuntime.contains(NewId)) return "DuplicateEntity: -NewId is in use (or 0); give an id no entity of the scene has";
            if (auto M = pScene->m_InstanceMembers.find(Id); M != pScene->m_InstanceMembers.end() && M->second.m_Root != Id)
                return "DuplicateEntity: this entity is a member of a prefab instance; copy the instance's root (a single member is not copied by itself yet)";

            auto& Ecs = xlioncore::Ecs(World());
            struct entry { xecs::scene::permanent_id m_Real, m_Shadow, m_Fresh; };
            std::vector<entry> Entries;

            // Every member saved under a shadow id, exactly as SnapshotSubtreeForRestore does (its comments say why the maps are put back)
            std::function<void(xecs::component::entity)> Walk = [&](xecs::component::entity Entity) noexcept
            {
                auto RtIt = pScene->m_RuntimeToLocal.find(Entity.m_Value);
                if (RtIt == pScene->m_RuntimeToLocal.end()) return;
                const auto RealId   = RtIt->second;
                const auto ShadowId = xscene::NextFreeEntityId(*pScene);
                Ecs.SaveSceneEntity(SceneGuid, ShadowId, Entity);
                pScene->m_LocalToRuntime.erase(ShadowId);
                pScene->m_RuntimeToLocal[Entity.m_Value] = RealId;
                Entries.push_back({ RealId, ShadowId, xecs::scene::invalid_permanent_id_v });
                if (auto* pChildren = Ecs.ChildrenOf(Entity)) { auto ChildList = pChildren->m_List; for (auto Child : ChildList) Walk(Child); }
            };
            Walk(pScene->m_LocalToRuntime.at(Id));
            if (Entries.empty()) return "DuplicateEntity: nothing to copy";

            // The new ids: the root's is given, the others are the next free ones above it
            std::unordered_map<std::uint64_t, xecs::scene::permanent_id> FreshOf;
            {
                auto Taken = [&](xecs::scene::permanent_id C) noexcept
                {
                    if (C == xecs::scene::invalid_permanent_id_v || pScene->m_LocalToRuntime.contains(C)) return true;
                    for (auto& E : Entries) if (E.m_Shadow == C || E.m_Fresh == C) return true;
                    return false;
                };
                auto Next = NewId;
                for (std::size_t i = 0; i < Entries.size(); ++i)
                {
                    if (i == 0) Entries[i].m_Fresh = NewId;
                    else { do { Next = static_cast<xecs::scene::permanent_id>(Next + 1); } while (Taken(Next)); Entries[i].m_Fresh = Next; }
                    FreshOf[static_cast<std::uint64_t>(Entries[i].m_Real)] = Entries[i].m_Fresh;
                }
                if (Taken(NewId) && Entries[0].m_Fresh == NewId) { bool bShadow = false; for (auto& E : Entries) bShadow |= E.m_Shadow == NewId; if (bShadow) return "DuplicateEntity: -NewId is in use; give another id"; }
            }

            // Loaded as new entities and registered under the new ids
            std::vector<xecs::component::entity> Loaded;
            for (auto& E : Entries)
            {
                if (auto Err = Ecs.LoadSceneEntity(*pScene, E.m_Shadow); Err) continue;
                auto ShadowIt = pScene->m_LocalToRuntime.find(E.m_Shadow);
                if (ShadowIt == pScene->m_LocalToRuntime.end()) continue;
                const auto NewEntity = ShadowIt->second;
                pScene->m_LocalToRuntime.erase(ShadowIt);
                pScene->m_LocalToRuntime[E.m_Fresh]         = NewEntity;
                pScene->m_RuntimeToLocal[NewEntity.m_Value] = E.m_Fresh;
                World().m_SceneMgr.MarkEntityNew(SceneGuid, E.m_Fresh);
                if (auto& C = pScene->m_PendingChanges[E.m_Fresh]; C.m_Deleted > 0) C.m_Deleted -= 1;    // made again after an Undo: see CreateEntity's Redo
                if (auto M = pScene->m_InstanceMembers.find(E.m_Real); M != pScene->m_InstanceMembers.end())
                {
                    auto Member = M->second;
                    if (auto R = FreshOf.find(static_cast<std::uint64_t>(Member.m_Root)); R != FreshOf.end()) Member.m_Root = R->second;
                    pScene->m_InstanceMembers[E.m_Fresh] = Member;
                }
                Loaded.push_back(NewEntity);
            }
            if (Loaded.empty()) return "DuplicateEntity: the copy could not be read back";

            // A reference to a member of the copied subtree points at the copy's member; any other stays
            for (auto Entity : Loaded)
            {
                Ecs.RemapLoadedEntityReferences(Entity, [&](std::int64_t Encoded) noexcept -> xecs::component::entity
                {
                    if (Encoded == 0) return {};
                    if (Encoded > 0)
                    {
                        auto Target = static_cast<xecs::scene::permanent_id>(Encoded);
                        if (auto F = FreshOf.find(static_cast<std::uint64_t>(Target)); F != FreshOf.end()) Target = F->second;
                        auto It = pScene->m_LocalToRuntime.find(Target);
                        return It != pScene->m_LocalToRuntime.end() ? It->second : xecs::component::entity{};
                    }
                    const auto ExtIndex = static_cast<std::size_t>(-Encoded - 1);
                    return ExtIndex < pScene->m_ExternalToRuntime.size() ? pScene->m_ExternalToRuntime[ExtIndex] : xecs::component::entity{};
                });
            }
            Ecs.LinkSceneChildren(*pScene);

            // Prefab instances inside the copy: their overrides and recipes, as a restore does
            std::vector<xecs::scene::permanent_id> Instances;
            for (auto& E : Entries)
            {
                auto It = pScene->m_LocalToRuntime.find(E.m_Fresh);
                if (It == pScene->m_LocalToRuntime.end()) continue;
                if (auto M = pScene->m_InstanceMembers.find(E.m_Fresh); M != pScene->m_InstanceMembers.end())
                { if (std::ranges::find(Instances, M->second.m_Root) == Instances.end()) Instances.push_back(M->second.m_Root); continue; }
                if (xlioncore::ComponentOf<xecs::editor::prefab_instance>(Ecs, It->second)) Ecs.ApplyPrefabInstancePropertyOverrides(It->second);
            }
            for (auto Root : Instances) Ecs.ApplyPrefabRecipeToMembers(*pScene, Root);

            // In the same folder, right after the one it was copied from
            if (const auto FolderId = xscene::FindFolderContaining(*pScene, Id); FolderId != xecs::scene::invalid_folder_id_v)
                if (auto FolderIt = std::ranges::find(pScene->m_Folders, FolderId, &xecs::scene::folder::m_Id); FolderIt != pScene->m_Folders.end())
                {
                    auto& L = FolderIt->m_Entities;
                    if (std::ranges::find(L, NewId) == L.end()) { auto At = std::ranges::find(L, Id); L.insert(At == L.end() ? L.end() : At + 1, NewId); }
                }
            World().m_SceneMgr.MarkEntityDirty(SceneGuid, NewId);
            return {};
        }

        void BackupCurrenState(xundo::undo_file& File) noexcept override
        {
            auto SceneArg = m_Parser.getOptionArgAs<std::string>(m_hScene, 0);
            auto NewArg   = m_Parser.getOptionArgAs<std::string>(m_hNewId, 0);
            const std::uint64_t Scene = std::holds_alternative<xerr>(SceneArg) ? 0 : std::strtoull(std::get<std::string>(SceneArg).c_str(), nullptr, 16);
            const xecs::scene::permanent_id NewId = std::holds_alternative<xerr>(NewArg) ? 0 : ParseEntityId(std::get<std::string>(NewArg));
            File.Write(Scene);
            File.Write(NewId);
        }

        void Undo(xundo::undo_file& File) noexcept override
        {
            std::uint64_t Scene = 0;               File.Read(Scene);
            xecs::scene::permanent_id NewId = 0;   File.Read(NewId);
            const auto SceneGuid = xecs::scene::guid{ .m_Instance = { Scene } };
            auto* pScene = World().m_SceneMgr.Find(SceneGuid);
            if (!pScene || !pScene->m_LocalToRuntime.contains(NewId)) return;

            // The copy's members, for the marks each got
            std::vector<xecs::scene::permanent_id> Members;
            std::function<void(xecs::component::entity)> Walk = [&](xecs::component::entity Entity) noexcept
            {
                if (auto It = pScene->m_RuntimeToLocal.find(Entity.m_Value); It != pScene->m_RuntimeToLocal.end()) Members.push_back(It->second);
                if (auto* pChildren = xlioncore::Ecs(World()).ChildrenOf(Entity)) { auto ChildList = pChildren->m_List; for (auto Child : ChildList) Walk(Child); }
            };
            Walk(pScene->m_LocalToRuntime.at(NewId));
            DeleteSubtreeByPermanentId(SceneContext(), SceneGuid, NewId);
            if (auto* p = World().m_SceneMgr.Find(SceneGuid)) for (auto M : Members) p->m_PendingChanges[M].m_New -= 1;      // the delete's own mark stays while the copy is gone
        }

        xcmdline::parser::handle m_hScene, m_hId, m_hNewId;
    };

    //================================================================================================
    // CopyEntity / PasteEntity - the clipboard of entities, as commands (Ctrl+C, Ctrl+X and Ctrl+V run them).
    // CopyEntity saves the entity and its whole child subtree aside AT ONCE, each member under a throwaway
    // shadow id (the machinery of DeleteEntity's Undo and of DuplicateEntity, see this file's top comment),
    // and answers the number of that clip. The clip is a snapshot: what is pasted is the entity as it was
    // when it was copied, whether it was changed or deleted since (so Cut is CopyEntity + DeleteEntity).
    // PasteEntity builds new entities from a clip, in the clip's own scene or in another one:
    //  - same scene: beside the original if it still lives, else under its old parent if that lives, else
    //    in its old folder; a reference to an entity outside the copied subtree stays where it pointed.
    //  - another scene: in the scene's first folder, with no parent; a reference to an entity outside the
    //    copied subtree is EMPTY (the same number names an unrelated entity there, or none).
    // Clips live for the run of the editor (the undo history is of the run too: a Redo of a paste reads
    // its clip again). The shadow files are never listed in a scene, so a Save neither keeps nor needs them.
    //================================================================================================
    struct entity_clip
    {
        struct entry { xecs::scene::permanent_id m_Real = 0, m_Shadow = 0; bool m_bMember = false; xecs::scene::instance_member m_Member; };
        xecs::scene::guid           m_Scene{};
        xecs::scene::permanent_id   m_Root   = xecs::scene::invalid_permanent_id_v;
        xecs::scene::permanent_id   m_Parent = xecs::scene::invalid_permanent_id_v;
        xecs::scene::folder_id      m_Folder = xecs::scene::invalid_folder_id_v;
        std::vector<entry>          m_Entries;
    };
    inline std::vector<entity_clip>& EntityClips() noexcept { static std::vector<entity_clip> s_Clips; return s_Clips; }

    struct copy_entity_query_cmd : scene_query_command
    {
        copy_entity_query_cmd(xundo::system& System, void* pDataBase) noexcept : scene_query_command(System, "CopyEntity", pDataBase) { RegisterArguments(); }
        const char* getCommandHelp() const noexcept override
        {
            return "Keeps a snapshot of an entity and its whole child subtree for PasteEntity, and answers its clip number. The snapshot is the entity as it is now: changing or deleting it afterwards does not change what is pasted. Changes nothing in the scene. Usage: CopyEntity -Scene hexguid -Id hexid";
        }
        void RegisterArguments() noexcept override
        {
            m_hScene = m_Parser.addOption("Scene", "Scene guid, 16 hex digits",                            true, 1);
            m_hId    = m_Parser.addOption("Id",    "The entity to copy, permanent_id, 8 or 16 hex digits", true, 1);
        }
        std::string Query() noexcept override
        {
            auto SceneArg = m_Parser.getOptionArgAs<std::string>(m_hScene, 0);
            auto IdArg    = m_Parser.getOptionArgAs<std::string>(m_hId, 0);
            if (std::holds_alternative<xerr>(SceneArg) || std::holds_alternative<xerr>(IdArg)) return "CopyEntity: bad arguments";
            const auto SceneGuid = ParseSceneGuid(std::get<std::string>(SceneArg));
            const auto Id        = ParseEntityId(std::get<std::string>(IdArg));
            auto& World = SceneContext().World();
            auto* pScene = World.m_SceneMgr.Find(SceneGuid);
            if (!pScene || !pScene->m_LocalToRuntime.contains(Id)) return "CopyEntity: the entity to copy was not found";
            if (auto M = pScene->m_InstanceMembers.find(Id); M != pScene->m_InstanceMembers.end() && M->second.m_Root != Id)
                return "CopyEntity: this entity is a member of a prefab instance; copy the instance's root (a single member is not copied by itself yet)";

            auto& Ecs = xlioncore::Ecs(World);
            entity_clip Clip;
            Clip.m_Scene  = SceneGuid;
            Clip.m_Root   = Id;
            Clip.m_Folder = xscene::FindFolderContaining(*pScene, Id);
            const auto RootEntity = pScene->m_LocalToRuntime.at(Id);
            if (auto* pParent = Ecs.ParentOf(RootEntity); pParent && pParent->m_Value.isValid())
                if (auto It = pScene->m_RuntimeToLocal.find(pParent->m_Value.m_Value); It != pScene->m_RuntimeToLocal.end()) Clip.m_Parent = It->second;

            std::function<void(xecs::component::entity)> Walk = [&](xecs::component::entity Entity) noexcept
            {
                auto RtIt = pScene->m_RuntimeToLocal.find(Entity.m_Value);
                if (RtIt == pScene->m_RuntimeToLocal.end()) return;
                const auto RealId   = RtIt->second;
                const auto ShadowId = xscene::NextFreeEntityId(*pScene);
                Ecs.SaveSceneEntity(SceneGuid, ShadowId, Entity);
                pScene->m_LocalToRuntime.erase(ShadowId);                  // (SaveEntity registered the shadow: see SnapshotSubtreeForRestore)
                pScene->m_RuntimeToLocal[Entity.m_Value] = RealId;
                entity_clip::entry E; E.m_Real = RealId; E.m_Shadow = ShadowId;
                if (auto M = pScene->m_InstanceMembers.find(RealId); M != pScene->m_InstanceMembers.end()) { E.m_bMember = true; E.m_Member = M->second; }
                Clip.m_Entries.push_back(std::move(E));
                if (auto* pChildren = Ecs.ChildrenOf(Entity)) { auto ChildList = pChildren->m_List; for (auto Child : ChildList) Walk(Child); }
            };
            Walk(RootEntity);
            if (Clip.m_Entries.empty()) return "CopyEntity: nothing to copy";
            const auto Count = Clip.m_Entries.size();
            EntityClips().push_back(std::move(Clip));
            return std::format("CopyEntity: clip {} ({} entit{})", EntityClips().size(), Count, Count == 1 ? "y" : "ies");
        }
        xcmdline::parser::handle m_hScene, m_hId;
    };

    struct paste_entity_cmd : scene_command
    {
        paste_entity_cmd(xundo::system& System, void* pDataBase) noexcept : scene_command(System, "PasteEntity", pDataBase) { RegisterArguments(); }
        const char* getCommandHelp() const noexcept override
        {
            return "Makes new entities from a clip of CopyEntity, in the clip's own scene or in another one (undoable - Undo deletes them). In its own scene the copy stands beside the original, or where the original was; in another scene it stands in the first folder, and what it pointed at outside itself is empty. Usage: PasteEntity -Scene hexguid -Clip number -NewId hexid";
        }
        void RegisterArguments() noexcept override
        {
            m_hScene = m_Parser.addOption("Scene", "The scene to paste into, guid, 16 hex digits",              true, 1);
            m_hClip  = m_Parser.addOption("Clip",  "The clip's number, as CopyEntity answered it",              true, 1);
            m_hNewId = m_Parser.addOption("NewId", "The new root's permanent_id: one that is not in use there", true, 1);
        }

        std::string Redo() noexcept override
        {
            auto SceneArg = m_Parser.getOptionArgAs<std::string>(m_hScene, 0);
            auto ClipArg  = m_Parser.getOptionArgAs<std::string>(m_hClip, 0);
            auto NewArg   = m_Parser.getOptionArgAs<std::string>(m_hNewId, 0);
            if (std::holds_alternative<xerr>(SceneArg) || std::holds_alternative<xerr>(ClipArg) || std::holds_alternative<xerr>(NewArg)) return "PasteEntity: bad arguments";
            const auto SceneGuid = ParseSceneGuid(std::get<std::string>(SceneArg));
            const auto NewId     = ParseEntityId(std::get<std::string>(NewArg));
            const auto ClipNo    = std::strtoull(std::get<std::string>(ClipArg).c_str(), nullptr, 10);
            if (ClipNo == 0 || ClipNo > EntityClips().size()) return "PasteEntity: there is no such clip (CopyEntity answers a clip's number; clips last while the editor runs)";
            const entity_clip Clip = EntityClips()[ClipNo - 1];             // (a copy: nothing below changes the clip)

            auto* pScene = World().m_SceneMgr.Find(SceneGuid);
            if (!pScene) return "PasteEntity: the scene to paste into is not open";
            if (NewId == xecs::scene::invalid_permanent_id_v || pScene->m_LocalToRuntime.contains(NewId)) return "PasteEntity: -NewId is in use (or 0); give an id no entity of the scene has";
            if (NewId > xecs::scene::max_permanent_id_v) return "PasteEntity: the id does not fit in 63 bits";
            const bool bSame = SceneGuid == Clip.m_Scene;
            auto& Ecs = xlioncore::Ecs(World());

            // Another scene: the clip's files are copied into it under the same shadow ids (a shadow id is a random one; one that is in use there is refused in words)
            if (!bSame)
            {
                for (auto& E : Clip.m_Entries) if (pScene->m_LocalToRuntime.contains(E.m_Shadow)) return "PasteEntity: an id of the clip is in use in this scene; copy the entity again and paste that";
                for (auto& E : Clip.m_Entries)
                {
                    const std::filesystem::path From = xecs::scene::details::EntityPath(World().m_SceneMgr, Clip.m_Scene, E.m_Shadow);
                    const std::filesystem::path To   = xecs::scene::details::EntityPath(World().m_SceneMgr, SceneGuid,    E.m_Shadow);
                    std::error_code Ec;
                    std::filesystem::create_directories(To.parent_path(), Ec);
                    std::filesystem::copy_file(From, To, std::filesystem::copy_options::overwrite_existing, Ec);
                    if (Ec) return "PasteEntity: the clip's files could not be read (" + Ec.message() + ")";
                }
            }

            // The new ids: the root's is given, the others are the next free ones above it (the same on a Redo: the scene is then as it was)
            std::unordered_map<std::uint64_t, xecs::scene::permanent_id> FreshOf;
            std::vector<xecs::scene::permanent_id> Fresh(Clip.m_Entries.size(), xecs::scene::invalid_permanent_id_v);
            {
                auto Taken = [&](xecs::scene::permanent_id C) noexcept
                {
                    if (C == xecs::scene::invalid_permanent_id_v || pScene->m_LocalToRuntime.contains(C)) return true;
                    for (auto& E : Clip.m_Entries) if (E.m_Shadow == C) return true;
                    for (auto F : Fresh) if (F == C) return true;
                    return false;
                };
                if (Taken(NewId)) return "PasteEntity: -NewId is in use; give another id";
                auto Next = NewId;
                for (std::size_t i = 0; i < Clip.m_Entries.size(); ++i)
                {
                    if (i == 0) Fresh[i] = NewId;
                    else { do { Next = static_cast<xecs::scene::permanent_id>(Next + 1); } while (Taken(Next)); Fresh[i] = Next; }
                    FreshOf[static_cast<std::uint64_t>(Clip.m_Entries[i].m_Real)] = Fresh[i];
                }
            }

            // Loaded as new entities and registered under the new ids
            std::vector<xecs::component::entity> Loaded;
            for (std::size_t i = 0; i < Clip.m_Entries.size(); ++i)
            {
                auto& E = Clip.m_Entries[i];
                if (auto Err = Ecs.LoadSceneEntity(*pScene, E.m_Shadow); Err) continue;
                auto ShadowIt = pScene->m_LocalToRuntime.find(E.m_Shadow);
                if (ShadowIt == pScene->m_LocalToRuntime.end()) continue;
                const auto NewEntity = ShadowIt->second;
                pScene->m_LocalToRuntime.erase(ShadowIt);
                pScene->m_LocalToRuntime[Fresh[i]]          = NewEntity;
                pScene->m_RuntimeToLocal[NewEntity.m_Value] = Fresh[i];
                World().m_SceneMgr.MarkEntityNew(SceneGuid, Fresh[i]);
                if (auto& C = pScene->m_PendingChanges[Fresh[i]]; C.m_Deleted > 0) C.m_Deleted -= 1;     // made again after an Undo: see CreateEntity's Redo
                if (E.m_bMember)
                {
                    auto Member = E.m_Member;
                    if (auto R = FreshOf.find(static_cast<std::uint64_t>(Member.m_Root)); R != FreshOf.end()) Member.m_Root = R->second;
                    pScene->m_InstanceMembers[Fresh[i]] = Member;
                }
                Loaded.push_back(NewEntity);
            }
            if (Loaded.empty() || !pScene->m_LocalToRuntime.contains(NewId)) return "PasteEntity: the clip could not be read back";

            // References: inside the subtree to the copy's member; outside it they stay in the clip's own scene and are empty in another
            for (auto Entity : Loaded)
            {
                Ecs.RemapLoadedEntityReferences(Entity, [&](std::int64_t Encoded) noexcept -> xecs::component::entity
                {
                    if (Encoded == 0) return {};
                    if (Encoded > 0)
                    {
                        auto Target = static_cast<xecs::scene::permanent_id>(Encoded);
                        if (auto F = FreshOf.find(static_cast<std::uint64_t>(Target)); F != FreshOf.end()) Target = F->second;
                        else if (!bSame) return {};
                        auto It = pScene->m_LocalToRuntime.find(Target);
                        return It != pScene->m_LocalToRuntime.end() ? It->second : xecs::component::entity{};
                    }
                    if (!bSame) return {};
                    const auto ExtIndex = static_cast<std::size_t>(-Encoded - 1);
                    return ExtIndex < pScene->m_ExternalToRuntime.size() ? pScene->m_ExternalToRuntime[ExtIndex] : xecs::component::entity{};
                });
            }
            Ecs.LinkSceneChildren(*pScene);

            // Prefab instances inside the copy: their overrides and recipes, as a restore does
            std::vector<xecs::scene::permanent_id> Instances;
            for (auto F : Fresh)
            {
                auto It = pScene->m_LocalToRuntime.find(F);
                if (It == pScene->m_LocalToRuntime.end()) continue;
                if (auto M = pScene->m_InstanceMembers.find(F); M != pScene->m_InstanceMembers.end())
                { if (std::ranges::find(Instances, M->second.m_Root) == Instances.end()) Instances.push_back(M->second.m_Root); continue; }
                if (xlioncore::ComponentOf<xecs::editor::prefab_instance>(Ecs, It->second)) Ecs.ApplyPrefabInstancePropertyOverrides(It->second);
            }
            for (auto Root : Instances) Ecs.ApplyPrefabRecipeToMembers(*pScene, Root);

            // Where it stands. A root that has a living parent is that parent's child (LinkSceneChildren did it) and is in no folder.
            const auto NewEntity = pScene->m_LocalToRuntime.at(NewId);
            bool bHasParent = false;
            if (auto* pParent = Ecs.ParentOf(NewEntity)) bHasParent = pParent->m_Value.isValid();
            if (!bHasParent)
            {
                auto FolderOf = [&](xecs::scene::folder_id Id) noexcept { return std::ranges::find(pScene->m_Folders, Id, &xecs::scene::folder::m_Id); };
                auto FolderIt = bSame && Clip.m_Folder != xecs::scene::invalid_folder_id_v ? FolderOf(Clip.m_Folder) : pScene->m_Folders.end();
                if (FolderIt == pScene->m_Folders.end()) FolderIt = pScene->m_Folders.begin();
                if (FolderIt != pScene->m_Folders.end())
                {
                    auto& L = FolderIt->m_Entities;
                    if (std::ranges::find(L, NewId) == L.end()) { auto At = bSame ? std::ranges::find(L, Clip.m_Root) : L.end(); L.insert(At == L.end() ? L.end() : At + 1, NewId); }
                }
            }
            World().m_SceneMgr.MarkEntityDirty(SceneGuid, NewId);
            return {};
        }

        void BackupCurrenState(xundo::undo_file& File) noexcept override
        {
            auto SceneArg = m_Parser.getOptionArgAs<std::string>(m_hScene, 0);
            auto NewArg   = m_Parser.getOptionArgAs<std::string>(m_hNewId, 0);
            const std::uint64_t Scene = std::holds_alternative<xerr>(SceneArg) ? 0 : std::strtoull(std::get<std::string>(SceneArg).c_str(), nullptr, 16);
            const xecs::scene::permanent_id NewId = std::holds_alternative<xerr>(NewArg) ? 0 : ParseEntityId(std::get<std::string>(NewArg));
            File.Write(Scene);
            File.Write(NewId);
        }

        void Undo(xundo::undo_file& File) noexcept override
        {
            std::uint64_t Scene = 0;               File.Read(Scene);
            xecs::scene::permanent_id NewId = 0;   File.Read(NewId);
            const auto SceneGuid = xecs::scene::guid{ .m_Instance = { Scene } };
            auto* pScene = World().m_SceneMgr.Find(SceneGuid);
            if (!pScene || !pScene->m_LocalToRuntime.contains(NewId)) return;
            std::vector<xecs::scene::permanent_id> Members;
            std::function<void(xecs::component::entity)> Walk = [&](xecs::component::entity Entity) noexcept
            {
                if (auto It = pScene->m_RuntimeToLocal.find(Entity.m_Value); It != pScene->m_RuntimeToLocal.end()) Members.push_back(It->second);
                if (auto* pChildren = xlioncore::Ecs(World()).ChildrenOf(Entity)) { auto ChildList = pChildren->m_List; for (auto Child : ChildList) Walk(Child); }
            };
            Walk(pScene->m_LocalToRuntime.at(NewId));
            DeleteSubtreeByPermanentId(SceneContext(), SceneGuid, NewId);
            if (auto* p = World().m_SceneMgr.Find(SceneGuid)) for (auto M : Members) p->m_PendingChanges[M].m_New -= 1;      // as DuplicateEntity's Undo
        }

        xcmdline::parser::handle m_hScene, m_hClip, m_hNewId;
    };
}

#endif // XSCENE_COMMANDS_ENTITY_LIFECYCLE_H
