#pragma once
#include <cctype>
#include <algorithm>

// The database the scene commands work on is the scene context; scene_command gives them World(), State() and SceneContext().
// Also the guid and value formats the scene commands take on the command line.
#include "dependencies/xundo/source/xundo_system.h"
#include "dependencies/xeditor/include/xeditor/commands.h"
#include "dependencies/xeditor/include/xeditor/serialize.h"
#include "dependencies/xLIONCore/src/tags/xlioncore_tags.h"
#include "dependencies/xLIONCore/src/physics/xlioncore_physics_api.h"
#include "dependencies/xLIONCore/src/game/xlioncore_editor.h"

namespace xscene::commands
{
    // Every scene command reaches its editor's world and state through its scene context: World(), State(), SceneContext().
    template<typename T_BASE>
    struct scene_command_mixin : T_BASE
    {
        using T_BASE::T_BASE;
        xecs::game_mgr::instance& World() noexcept { return this->template get<scene_context>().World(); }
        scene_state&              State() noexcept { return this->template get<scene_context>().m_State; }
        scene_context&       SceneContext() noexcept { return this->template get<scene_context>(); }
    };
    using scene_command       = scene_command_mixin<xundo::command_base>;
    using scene_query_command = scene_command_mixin<xundo::query_command_base>;

    // Shared by select_cmd/toggle_multi_select_cmd/clear_selection_cmd - all three snapshot/restore
    // the exact same fields. m_SelectedEntity (the live runtime handle) is deliberately NOT part of
    // the snapshot - it's a cache, always re-resolved fresh from {m_SelectedEntityScene,
    // m_SelectedEntityId} via the scene's own m_LocalToRuntime map on restore (through the context's
    // World()), matching this project's own
    // standing rule of never carrying a raw runtime handle across a boundary where the world could
    // have changed underneath it - an Undo/Redo step is exactly such a boundary, potentially long
    // after the entity in question was last touched.
    inline void BackupSelection(scene_context& Ctx, xundo::undo_file& File) noexcept
    {
        auto& S = Ctx.m_State;
        File.Write(S.m_SelectedEntityId);
        File.Write(S.m_SelectedEntityScene);
        File.Write(static_cast<std::uint32_t>(S.m_MultiSelectedEntityIds.size()));
        for (auto Id : S.m_MultiSelectedEntityIds) File.Write(Id);
        File.Write(static_cast<std::uint32_t>(S.m_MultiSelectOrder.size()));
        for (auto Id : S.m_MultiSelectOrder) File.Write(Id);
        File.Write(S.m_MultiSelectScene);
        File.Write(S.m_bRootSelected);
    }

    inline void RestoreSelection(scene_context& Ctx, xundo::undo_file& File) noexcept
    {
        auto& S = Ctx.m_State;

        File.Read(S.m_SelectedEntityId);
        File.Read(S.m_SelectedEntityScene);

        S.m_SelectedEntity = {};
        if (S.m_SelectedEntityId != xecs::scene::invalid_permanent_id_v)
        {
            if (auto* pScene = Ctx.World().m_SceneMgr.Find(S.m_SelectedEntityScene))
            {
                if (auto It = pScene->m_LocalToRuntime.find(S.m_SelectedEntityId); It != pScene->m_LocalToRuntime.end())
                    S.m_SelectedEntity = It->second;
            }
        }

        std::uint32_t Count = 0;
        File.Read(Count);
        S.m_MultiSelectedEntityIds.clear();
        for (std::uint32_t i = 0; i < Count; ++i)
        {
            xecs::scene::permanent_id Id{};
            File.Read(Id);
            S.m_MultiSelectedEntityIds.insert(Id);
        }

        File.Read(Count);
        S.m_MultiSelectOrder.clear();
        S.m_MultiSelectOrder.reserve(Count);
        for (std::uint32_t i = 0; i < Count; ++i)
        {
            xecs::scene::permanent_id Id{};
            File.Read(Id);
            S.m_MultiSelectOrder.push_back(Id);
        }

        File.Read(S.m_MultiSelectScene);
        File.Read(S.m_bRootSelected);
        S.m_bEntityInspectorDirty = true;
    }

    // Parses a scene guid formatted as 16 hex digits (see FormatSceneGuid, below) back into a
    // xecs::scene::guid - the two are always used as a pair, never guid <-> guid elsewhere in the
    // codebase, since this hex text form only exists for command-line argument round-tripping. Shared
    // by every command that needs to name a scene (selection, property edits, and whatever future
    // phases need it too) - not scoped to one command file.
    inline xecs::scene::guid ParseSceneGuid(std::string_view Text) noexcept
    {
        return xecs::scene::guid{ .m_Instance = { std::strtoull(std::string(Text).c_str(), nullptr, 16) } };
    }

    inline std::string FormatSceneGuid(xecs::scene::guid Guid) noexcept
    {
        return std::format("{:016X}", Guid.m_Instance.m_Value);
    }

    // Parses/formats an entity permanent_id in hex - standardizes it to match every other
    // id/guid a command ever takes (Scene/Component/TypeGuid/Level/Folder are all hex already).
    // permanent_id used to be the one remaining decimal field (parsed via plain std::stoul) - direct
    // user report: "I think we need to standardize the way we do GUIDs.... I think they should always
    // be in hex." xecs::scene::permanent_id is 64 bits (prefab plan phase 2): an id that fits in 32 bits is
    // written with 8 digits (every id of before the widening reads the same), a larger one with 16;
    // either width is accepted (xecs_scene.h's FormatPermanentId/ParsePermanentId).
    inline xecs::scene::permanent_id ParseEntityId(std::string_view Text) noexcept
    {
        return xecs::scene::ParsePermanentId(std::string(Text).c_str());
    }

    inline std::string FormatEntityId(xecs::scene::permanent_id Id) noexcept
    {
        return xecs::scene::FormatPermanentId(Id);
    }

    // xproperty::settings::AnyToString (my_properties.h, shared xproperty lib) only knows the
    // project-wide atomic_types_tuple - it has no case for xecs::component::entity, which is
    // registered as ITS OWN var_type<> specialization inside xECS instead
    // (xecs_entity_xproperty_bridge.h), specifically because my_properties.h can't see xecs types
    // without a circular include. That's fine for every existing caller (SetLivePropertyValue etc.
    // never had to print one back out as text) - but any generic property-value-to-string walk
    // (DescribeEntity, SnapshotComponentProperties for Add/Remove Component undo) hits a live
    // component with an entity_reference (or any other entity-handle-valued property) and asserts
    // in AnyToString's `default: assert(false)` - confirmed live via a real crash: DescribeEntity on
    // an entity carrying an EntityReference component. Fixed by special-casing entity's own guid
    // here (the xECS consumer layer), matching the same layering the var_type<> bridge
    // itself already established, rather than teaching the shared xproperty lib about a type it's
    // architecturally not allowed to know about.
    inline bool bIsAnyToStringSafeType(std::uint32_t GUID) noexcept
    {
        return GUID == xproperty::settings::var_type<std::int32_t>::guid_v
            || GUID == xproperty::settings::var_type<std::uint32_t>::guid_v
            || GUID == xproperty::settings::var_type<std::int16_t>::guid_v
            || GUID == xproperty::settings::var_type<std::uint16_t>::guid_v
            || GUID == xproperty::settings::var_type<std::int8_t>::guid_v
            || GUID == xproperty::settings::var_type<std::uint8_t>::guid_v
            || GUID == xproperty::settings::var_type<float>::guid_v
            || GUID == xproperty::settings::var_type<double>::guid_v
            || GUID == xproperty::settings::var_type<std::string>::guid_v
            || GUID == xproperty::settings::var_type<std::wstring>::guid_v
            || GUID == xproperty::settings::var_type<std::uint64_t>::guid_v
            || GUID == xproperty::settings::var_type<std::int64_t>::guid_v
            || GUID == xproperty::settings::var_type<bool>::guid_v
            || GUID == xproperty::settings::var_type<xresource::full_guid>::guid_v
            ;
    }

    // What comes along with a component a person adds (0: nothing). A character's body moves in physics steps, 60 a second; drawn in steps too it jitters at any faster picture rate, and its feet with it.
    // Nobody should have to know that a RenderTransform cures it: it is added with it, is seen in the Inspector like any other component, and can be removed. The same for a body on a joint, a door or a drawer: a hand
    // stays on it while it moves, and went 1 cm to and fro on the handle
    inline xecs::component::type::guid ComesWith(xecs::component::type::guid Component) noexcept
    {
        for (const auto G : { xecs::component::type::guid{ "xlioncore::physics::character_controller" }, xecs::component::type::guid{ "xlioncore::physics::physics_joint" } }) if (Component.m_Value == G.m_Value) return xecs::component::type::guid{ "xlioncore::render_transform" };
        return {};
    }

    // A component given to a command: its guid in hex (what the lists print) or its name ("Transform", "PhysicsColliderBox"; any case). 0 when it is neither.
    inline std::uint64_t ParseComponentArg(scene_context& Ed, const std::string& Text) noexcept
    {
        const bool bHex = !Text.empty() && Text.size() <= 16 && std::all_of(Text.begin(), Text.end(), [](unsigned char c) noexcept { return std::isxdigit(c) != 0; });
        if (bHex && Text.size() >= 12) return std::strtoull(Text.c_str(), nullptr, 16);         // a guid (no component is named with twelve hex digits)
        std::vector<const xecs::component::type::info*> Types;
        xlioncore::Ecs(Ed.World()).ListComponentTypes(Types);
        for (const auto* pInfo : Types)
            if (pInfo->m_pName && _stricmp(pInfo->m_pName, Text.c_str()) == 0) return pInfo->m_Guid.m_Value;
        return bHex ? std::strtoull(Text.c_str(), nullptr, 16) : 0;
    }

    // AnyToString (my_properties.h, shared xproperty lib) asserts(false) on any type outside its own
    // fixed atomic list - by design, meant to catch a genuinely new atomic type nobody taught it to
    // print yet (xPropertyImGuiInspector.cpp's own bIsSnapshotableType guards its one internal caller
    // the same way, with the identical comment). FormatPropertyValue is xscene's only other caller and
    // had no such guard - confirmed live as a real Debug-build crash the moment a property whose value
    // isn't one of those atomic types (a compound/vector-valued leaf, an enum-backed virtual property,
    // etc.) reached here. Mirrors the existing xecs::component::entity special-case below: unknown
    // types now degrade to a placeholder instead of crashing the whole editor.
    inline int FormatPropertyValue(std::span<char> Buffer, const xproperty::any& Data) noexcept
    {
        if (Data.getTypeGuid() == xproperty::settings::var_type<xecs::component::entity>::guid_v)
        {
            const auto E = Data.get<xecs::component::entity>();
            if (!E.isValid()) return sprintf_s(Buffer.data(), Buffer.size(), "invalid");
            return sprintf_s(Buffer.data(), Buffer.size(), "runtime-entity %016llX", (unsigned long long)E.m_Value);
        }
        if (Data.isEnum())
        {
            const char* pName = Data.getEnumString();
            return pName ? sprintf_s(Buffer.data(), Buffer.size(), "%s", pName) : sprintf_s(Buffer.data(), Buffer.size(), "%u", Data.getEnumValue());
        }
        if (!bIsAnyToStringSafeType(Data.getTypeGuid()))
            return sprintf_s(Buffer.data(), Buffer.size(), "<unsupported>");
        // A string longer than the caller's buffer (a Ragdoll's 24-take RecoverClips: DescribeEntity's 256) asserted "Buffer too small" in the
        // CRT and killed the editor: cut with "..." instead
        if (Data.getTypeGuid() == xproperty::settings::var_type<std::string>::guid_v && Buffer.size() > 4)
        {
            const auto& S = Data.get<std::string>();
            if (S.size() >= Buffer.size()) return sprintf_s(Buffer.data(), Buffer.size(), "%.*s...", int(Buffer.size() - 4), S.c_str());
        }
        // The same for a wide string (a Text's words: a paragraph of a lesson's label killed the editor the same way). A character may take
        // up to 3 bytes once printed, so a string that might not fit is cut here, plain ASCII kept and anything else printed as '?'.
        if (Data.getTypeGuid() == xproperty::settings::var_type<std::wstring>::guid_v && Buffer.size() > 4)
        {
            const auto& W = Data.get<std::wstring>();
            if (W.size() * 3 >= Buffer.size())
            {
                std::size_t n = 0;
                for (const wchar_t C : W)
                {
                    if (n + 4 >= Buffer.size()) break;
                    Buffer[n++] = (C >= 0x20 && C < 0x7F) ? static_cast<char>(C) : (C == L'\n' ? ' ' : '?');
                }
                if (n < W.size()) { Buffer[n++] = '.'; Buffer[n++] = '.'; Buffer[n++] = '.'; }
                Buffer[n] = 0;
                return static_cast<int>(n);
            }
        }
        return xproperty::settings::AnyToString(Buffer, Data);
    }

    // Direct user design (2026-09-29): moving a static entity's Transform while Playing must not
    // silently desync visuals (Render reads Transform directly, unaffected by static_tag) from physics
    // (statics are excluded from Physics's own per-frame scan - xlioncore_physics_system.h - so it
    // would never notice a live move). Demoting to Kinematic instead reuses the exact same
    // static/dynamics/kinematic resolution physics_body already has - no new mechanism, Physics's
    // regular scan just picks the entity back up next tick and pushes the moved pose into Box3D
    // correctly. Safe by construction: any edit made while Playing is discarded on Stop (StopPlay does
    // a full GameMgr rebuild + reload from disk - xlevel_session.h) unless explicitly kept via "Keep
    // Play Mode Changes" - this demotion reverts right along with everything else, matching Unity's
    // own "Play Mode changes don't persist" convention.
    //
    // Deliberately NOT xscene_commands_component_edit.h's MigrateEntityComponents (same shape, scene
    // map re-pointing included) - that file already includes THIS one, so calling it from here would
    // be circular. Small enough to inline directly rather than restructure the include graph for it.
    // Not undo-routed: an implicit side effect of an edit that's already its own undo step, not a
    // separate user action.
    inline void DemoteStaticIfPlaying(scene_context& Ed, xecs::scene::guid SceneGuid, xecs::scene::permanent_id Id) noexcept
    {
        if (!Ed.World().m_isRunning) return;

        auto* pScene = Ed.World().m_SceneMgr.Find(SceneGuid);
        if (!pScene) return;
        auto It = pScene->m_LocalToRuntime.find(Id);
        if (It == pScene->m_LocalToRuntime.end()) return;
        const auto OldEntity = It->second;

        // static_tag is a tag: no pool storage, only a bit of the entity's archetype, so presence is asked of the xECSEditor (the copy of the core the world belongs to), never read from a bit id of this binary.
        auto& Ecs = xlioncore::Ecs(Ed.World());
        const auto StaticTag = xlioncore::GuidOf<xlioncore::static_tag>();
        if (!Ecs.HasComponent(OldEntity, StaticTag)) return;

        const std::array Sub{ StaticTag };
        const auto NewEntity = Ecs.RemoveComponents(OldEntity, Sub);

        pScene->m_RuntimeToLocal.erase(OldEntity.m_Value);
        pScene->m_LocalToRuntime[Id]                = NewEntity;
        pScene->m_RuntimeToLocal[NewEntity.m_Value] = Id;

        if (Ed.m_State.m_SelectedEntityId == Id && Ed.m_State.m_SelectedEntityScene == SceneGuid)
        {
            Ed.m_State.m_SelectedEntity        = NewEntity;
            Ed.m_State.m_bEntityInspectorDirty = true;
        }
    }

    // The dynamic-body counterpart to DemoteStaticIfPlaying above. Physics::OnUpdate deliberately
    // never looks at a dynamic body's Dirty flag (a live dynamic body is physics-authoritative - see
    // xlioncore_physics_system.h's own comment) - the editor is a privileged caller here, not
    // gameplay code: a gizmo drag or Inspector edit while Playing is a deliberate human action, so it
    // goes straight through xlioncore::physics::TeleportDynamicBody (ordinary cross-DLL call, not
    // GetProcAddress - see xlioncore_physics_api.h). No-ops via that function's own checks if the
    // entity has no live body or isn't currently Dynamic (static/kinematic already have their own
    // paths). Position/Rotation only, not Scale - resize is collider geometry, not pose, and isn't
    // handled for anyone yet (see xlion_construction_component_idea memory).
    inline void TeleportDynamicIfPlaying(scene_context& Ed, xecs::scene::guid SceneGuid, xecs::scene::permanent_id Id, const xmath::fvec3& Position, const xmath::fquat& Rotation) noexcept
    {
        if (!Ed.World().m_isRunning) return;

        auto* pScene = Ed.World().m_SceneMgr.Find(SceneGuid);
        if (!pScene) return;
        auto It = pScene->m_LocalToRuntime.find(Id);
        if (It == pScene->m_LocalToRuntime.end()) return;

        if (auto* pEcs = xlioncore::EditorOf(Ed.World())) pEcs->TeleportDynamicBody(It->second, Position, Rotation);        // through the xECSEditor of the world's own copy of the core
    }

    // One property of a component's data (Path as the console names it, "Transform/Position/X") set from its text, the way SetProperty
    // decodes it: the value's type is the property's own (enums by name). For data not yet in the world (an entity being made, C69)
    inline bool SetDataPropertyText(void* pData, const xecs::component::type::info& Info, const std::string& Path, const std::string& Text) noexcept
    {
        if (!pData || !Info.m_pPropertyTable) return false;
        xproperty::settings::context Context;
        xproperty::any Current;
        xproperty::sprop::collector(pData, *Info.m_pPropertyTable, Context, [&](const char* pName, xproperty::any&& Data, const xproperty::type::members&, bool, const void*) noexcept
        {
            if (Path == pName) Current = std::move(Data);
        });
        if (!Current.m_pType) return false;
        xproperty::any Value; std::string Mutable = Text;
        xproperty::settings::StringToAny(Value, Current.getTypeGuid(), std::span<char>(Mutable.data(), Mutable.size()));
        std::string Error;
        xproperty::sprop::setProperty(Error, pData, *Info.m_pPropertyTable, xproperty::sprop::container::prop{ Path, Value }, Context);
        return Error.empty();
    }
}

