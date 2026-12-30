#ifndef XSCENE_COMMANDS_PROPERTY_EDIT_H
#define XSCENE_COMMANDS_PROPERTY_EDIT_H
#pragma once

// Property editing - phase 2 of the command/undo plan. Replaces
// entity_inspector_bridge::m_OnPropertyChanged's own DIRECT, unconditional override-recording
// (xscene_entity_inspector_bridge.h - "every commit... writes only the new value... there is no automatic
// 'values now match, drop the diff' comparison anywhere") with a real xundo command whose Redo()/
// Undo() BOTH apply a value AND record the override for THAT value - so Undo doesn't just revert the
// live property, it also correctly reverts what the override bookkeeping remembers, instead of
// leaving a stale "overridden to the value you just undid" entry behind. Direct user warning before
// this was written: "careful with resetting the overrides."
//
// Deliberately does NOT go through xproperty::inspector::BeginEdit/CommitEdit's own whole-component
// snapshot bracket (see this project's own research into that mechanism before writing this file) -
// that bracket's m_OnChangeEvent notification carries a bracket LABEL and a multi-line blob, not a
// real property path and scalar value, which is exactly why the EXISTING "Revert Override" action
// has to set m_bSuppressOverrideTracking around it to avoid corrupting m_PropertyOverrides. This
// command instead calls xproperty::sprop::setProperty directly with the exact scalar Before/After
// values entity_inspector_bridge::m_OnPropertyChanged already has on hand (Cmd.m_Original/
// Cmd.m_NewValue, from the ORDINARY per-row commit path, not the bracket) - no suppression flag
// needed because this path never fires m_OnChangeEvent again in the first place.
#include "plugins/xscene.plugin/source/Editor/xscene_command_context.h"
#include "dependencies/xLIONCore/src/transform/xlioncore_transform.h"

namespace xscene::commands
{
    // Shared by set_property_cmd's own Redo()/Undo() - resolves the live component pointer for
    // {SceneGuid, Id, ComponentGuid}, matching entity_inspector_bridge::m_OnGetComponentPointer's own
    // pool-lookup pattern exactly (xscene_entity_inspector_bridge.h) - re-derived fresh every call rather
    // than cached, since a pool address is only ever valid for the frame/call that resolved it.
    struct resolved_property_target
    {
        xecs::component::entity            m_Entity{};
        const xecs::component::type::info* m_pInfo = nullptr;
        void*                              m_pInstance = nullptr;
        scene_context*                     m_pEd = nullptr;     // the editor this was resolved in: a SHARE edit moves the entity, so it needs the world
    };

    inline resolved_property_target ResolvePropertyTarget(scene_context& Ed, xecs::scene::guid SceneGuid, xecs::scene::permanent_id Id, std::uint64_t ComponentGuidValue) noexcept
    {
        resolved_property_target Out;
        Out.m_pEd = &Ed;

        auto* pScene = Ed.World().m_SceneMgr.Find(SceneGuid);
        if (!pScene) return Out;
        auto It = pScene->m_LocalToRuntime.find(Id);
        if (It == pScene->m_LocalToRuntime.end()) return Out;
        Out.m_Entity = It->second;

        // The data of the component (a SHARE component through the entity that holds it) and what describes it: found inside the copy of the core the world belongs to.
        Out.m_pInstance = xlioncore::Ecs(Ed.World()).ResolveComponent(Out.m_Entity, xecs::component::type::guid{ ComponentGuidValue }, Out.m_pInfo);
        if (!Out.m_pInstance) Out.m_pInfo = nullptr;
        return Out;
    }

    // Every unregistered enum shares TypeGuid 1 (var_type<T>'s own add_unregistered_enum<true,T>
    // specialization, my_properties.h) - StringToAny has no case for it and hits its own
    // `default: assert(false)`, because a bare TypeGuid can never carry a SPECIFIC enum's
    // m_RegisteredEnumSpan. FormatPropertyValue (xscene_command_context.h) already prints an enum as
    // its item name via any::isEnum()/getEnumString() - this is the write-side counterpart: read the
    // CURRENT live value with the same xproperty::sprop::collector walk m_OnOverrideReset already uses
    // (xscene_entity_inspector_bridge.h) to get an any carrying the real m_pType (and its enum span),
    // match ValueStr against an enum_item name (numeric fallback for anything that isn't one), and
    // overwrite the any's raw bytes in place - safe because an enum's storage is POD, the same
    // guarantee any::getCastValue's own read-side switch on m_pType->m_Size already relies on.
    inline bool ResolveEnumAny(void* pInstance, const xproperty::type::object& Obj, const std::string& Path, const std::string& ValueStr, xproperty::any& OutValue) noexcept
    {
        xproperty::settings::context Context;
        bool bFound = false;
        xproperty::sprop::collector(pInstance, Obj, Context, [&](const char* pPropertyName, xproperty::any&& Data, const xproperty::type::members&, bool, const void*) noexcept
        {
            if (Path == pPropertyName) { OutValue = std::move(Data); bFound = true; }
        });
        if (!bFound || !OutValue.isEnum()) return false;

        std::uint32_t EnumValue = static_cast<std::uint32_t>(std::strtoul(ValueStr.c_str(), nullptr, 10));
        for (auto& E : OutValue.getEnumSpan())
        {
            if (ValueStr == E.m_pName) { EnumValue = E.m_Value; break; }
        }

        switch (OutValue.m_pType->m_Size)
        {
        case 1: OutValue.storageAs<std::uint8_t>()  = static_cast<std::uint8_t>(EnumValue);  break;
        case 2: OutValue.storageAs<std::uint16_t>() = static_cast<std::uint16_t>(EnumValue); break;
        case 4: OutValue.storageAs<std::uint32_t>() = static_cast<std::uint32_t>(EnumValue); break;
        case 8: OutValue.storageAs<std::uint64_t>() = static_cast<std::uint64_t>(EnumValue); break;
        default: assert(false); break;
        }
        return true;
    }

    // Sets the LIVE property value only (StringToAny-decode + xproperty::sprop::setProperty) - no
    // override bookkeeping at all. Split out from the old, single ApplyPropertyAndRecordOverride so
    // Undo can also reach the "set the value, then REMOVE the override" path below (see
    // RemovePropertyOverride's own comment) without duplicating the decode/setProperty call.
    inline void SetLivePropertyValue(const resolved_property_target& Target, const std::string& Path, std::uint32_t TypeGuid, const std::string& ValueStr) noexcept
    {
        if (!Target.m_pInfo || !Target.m_pInstance) return;

        // SHARE: never mutate the interned value in place (would affect every entity sharing it).
        // Copy-on-write re-intern via getOrCreatePoolFamilyFromSameArchetype + MoveIn.
        if (Target.m_pInfo->m_TypeID == xecs::component::type::id::SHARE)
        {
            auto* pCtx = Target.m_pEd;                                  // (not a global lookup: that one finds nothing when the edit comes from a command line)
            if (!pCtx) return;

            std::vector<std::byte> Temp(Target.m_pInfo->m_Size);
            std::memcpy(Temp.data(), Target.m_pInstance, Target.m_pInfo->m_Size);

            xproperty::any Value;
            if (TypeGuid == 1)
            {
                if (!ResolveEnumAny(Temp.data(), *Target.m_pInfo->m_pPropertyTable, Path, ValueStr, Value)) return;
            }
            else
            {
                std::string ValueStrMutable = ValueStr;
                xproperty::settings::StringToAny(Value, TypeGuid, std::span<char>(ValueStrMutable.data(), ValueStrMutable.size()));
            }
            std::string SetError;
            xproperty::settings::context Context;
            xproperty::sprop::setProperty(SetError, Temp.data(), *Target.m_pInfo->m_pPropertyTable, xproperty::sprop::container::prop{ Path, Value }, Context);

            pCtx->World().ReinternShareComponent(Target.m_Entity, *Target.m_pInfo, Temp.data());
            return;
        }

        xproperty::any Value;
        if (TypeGuid == 1)
        {
            if (!ResolveEnumAny(Target.m_pInstance, *Target.m_pInfo->m_pPropertyTable, Path, ValueStr, Value)) return;
        }
        else
        {
            std::string ValueStrMutable = ValueStr; // StringToAny takes a non-const span
            xproperty::settings::StringToAny(Value, TypeGuid, std::span<char>(ValueStrMutable.data(), ValueStrMutable.size()));
        }

        std::string SetError;
        xproperty::settings::context Context;
        xproperty::sprop::setProperty(SetError, Target.m_pInstance, *Target.m_pInfo->m_pPropertyTable, xproperty::sprop::container::prop{ Path, Value }, Context);
    }

    // Non-creating check: does an override entry already exist for this exact Path? Read-only
    // counterpart to FindOrCreateOverrideEntry - used by set_property_cmd::BackupCurrenState (which
    // xundo::system::Execute always calls BEFORE Redo() - see set_property_cmd's own top comment) to
    // record whether THIS edit is the one that would newly create the override, so Undo can tell
    // "restore the override to its prior value" (one already existed) apart from "there was no
    // override at all" (must be fully removed on Undo, not just set back to Before - see
    // RemovePropertyOverride's own comment, and the direct user report this fixes: "when I override a
    // property then I undo it... it needs to go back to a non-overwritten property").
    inline bool HasPropertyOverride(scene_context& Ed, xecs::component::entity Entity, const xecs::component::type::info& Info, const std::string& Path) noexcept
    {
        auto Ctx = xscene::FindContainingPrefabInstance(Ed.World(), Entity);
        if (Ctx.m_pPI == nullptr) return false;
        for (auto& C : Ctx.m_pPI->m_lComponents)
        {
            if (C.m_ComponentTypeGuid != Info.m_Guid.m_Value) continue;
            if (!std::ranges::equal(C.m_Member, Ctx.m_Member)) continue;
            for (auto& O : C.m_PropertyOverrides)
                if (O.m_PropertyName == Path) return true;
            return false;
        }
        return false;
    }

    // Records/updates the override entry for Path with ValueStr - exactly matching
    // entity_inspector_bridge::m_OnPropertyChanged's own former inline bookkeeping (dirty-marking the
    // edited entity AND the prefab instance's own root when they differ, then FindOrCreateOverrideEntry
    // + write-or-update the matching prefab_property_override). Used by Redo() (After value) and by
    // Undo() ONLY when an override already existed before this edit (Before value) - see
    // set_property_cmd::Undo for the other case.
    inline void RecordPropertyOverride(scene_context& Ed, const resolved_property_target& Target, xecs::scene::guid SceneGuid, xecs::scene::permanent_id Id, const std::string& Path, const std::string& ValueStr) noexcept
    {
        if (!Target.m_pInfo) return;

        Ed.World().m_SceneMgr.MarkEntityDirty(SceneGuid, Id);

        auto Ctx = xscene::FindContainingPrefabInstance(Ed.World(), Target.m_Entity);
        if (Ctx.m_pPI == nullptr) return;

        if (Ctx.m_RootEntity.m_Value != Target.m_Entity.m_Value)
        {
            if (auto* pScene = Ed.World().m_SceneMgr.Find(SceneGuid))
            {
                if (auto RootIt = pScene->m_RuntimeToLocal.find(Ctx.m_RootEntity.m_Value); RootIt != pScene->m_RuntimeToLocal.end())
                    Ed.World().m_SceneMgr.MarkEntityDirty(SceneGuid, RootIt->second);
            }
        }

        // The latest edit goes last: an instance applies its overrides in order, so one property that sets several (a Mesh parameter's
        // Override text after an edit of one of its channels) ends as it was edited
        auto& CompOverride = xscene::FindOrCreateOverrideEntry(*Ctx.m_pPI, Target.m_pInfo->m_Guid.m_Value, Ctx.m_Member);
        std::erase_if(CompOverride.m_PropertyOverrides, [&](const xecs::editor::prefab_property_override& O) { return O.m_PropertyName == Path; });
        CompOverride.m_PropertyOverrides.push_back(xecs::editor::prefab_property_override{ .m_PropertyName = Path, .m_PropertyValueAsString = ValueStr });
    }

    // Removes the override entry for Path entirely - the property goes back to genuinely inherited
    // from the prefab, not merely reset to whatever value it held before this edit. Exact same
    // bookkeeping as entity_inspector_bridge's own "Revert Override" action
    // (xscene_entity_inspector_bridge.h, m_OnOverrideReset): erase the matching property override, and if the
    // owning component's override list is now empty, erase that whole component-override entry too -
    // otherwise a component would be left behind in xecs::editor::prefab_instance::m_lComponents with
    // an empty m_PropertyOverrides, which every other override-authoring path in this codebase treats
    // as "this component has overrides" (e.g. the Entity Properties panel's own override-tint check).
    inline void RemovePropertyOverride(scene_context& Ed, const resolved_property_target& Target, xecs::scene::guid SceneGuid, xecs::scene::permanent_id Id, const std::string& Path) noexcept
    {
        if (!Target.m_pInfo) return;

        // The value was just put back, so the entity differs from its file whether or not it belongs to a prefab instance. Without this
        // mark a plain entity's SetProperty, Save, Undo, Save wrote nothing: the file kept the value the person had undone, and it came
        // back at the next open (found 2026-12-31 by test_a_value_changed_saved_and_undone_is_the_old_value_in_the_files).
        Ed.World().m_SceneMgr.MarkEntityDirty(SceneGuid, Id);

        auto Ctx = xscene::FindContainingPrefabInstance(Ed.World(), Target.m_Entity);
        if (Ctx.m_pPI == nullptr) return;

        for (auto& C : Ctx.m_pPI->m_lComponents)
        {
            if (C.m_ComponentTypeGuid != Target.m_pInfo->m_Guid.m_Value) continue;
            if (!std::ranges::equal(C.m_Member, Ctx.m_Member)) continue;
            std::erase_if(C.m_PropertyOverrides, [&](auto& O) noexcept { return O.m_PropertyName == Path; });
            if (C.m_PropertyOverrides.empty())
            {
                auto& MemberPath = Ctx.m_Member;
                const auto ComponentGuidValue = Target.m_pInfo->m_Guid.m_Value;
                std::erase_if(Ctx.m_pPI->m_lComponents, [&](auto& CC) noexcept { return CC.m_ComponentTypeGuid == ComponentGuidValue && std::ranges::equal(CC.m_Member, MemberPath); });
            }
            break;
        }

        Ed.World().m_SceneMgr.MarkEntityDirty(SceneGuid, Id);
        if (Ctx.m_RootEntity.m_Value != Target.m_Entity.m_Value)
        {
            if (auto* pScene = Ed.World().m_SceneMgr.Find(SceneGuid))
            {
                if (auto RootIt = pScene->m_RuntimeToLocal.find(Ctx.m_RootEntity.m_Value); RootIt != pScene->m_RuntimeToLocal.end())
                    Ed.World().m_SceneMgr.MarkEntityDirty(SceneGuid, RootIt->second);
            }
        }
    }

    //================================================================================================
    // SetProperty - one committed edit on one property (the ordinary per-row inspector commit path,
    // not the whole-component snapshot bracket - see this file's own top comment). BackupCurrenState
    // writes EVERYTHING Undo(File) needs (Scene/Id/Component/Path/TypeGuid/Before) - Undo() never has
    // fresh command-line args available the way Redo() does (xundo::system::Undo() calls Undo(File)
    // directly, without re-Parse()-ing the stored command string first), and relying on this
    // command's own m_Parser state would break the moment a SECOND property edit ran Execute() again
    // before the FIRST one was undone (m_Parser is one shared instance per command TYPE, not per
    // history entry).
    //================================================================================================
    // The current value of one property as text, and its type guid: what SetProperty needs to say about the value it replaces. False when the path is not a property of the component.
    inline bool ReadPropertyText(const resolved_property_target& Target, const std::string& Path, std::uint32_t& TypeGuid, std::string& Text) noexcept
    {
        if (!Target.m_pInfo || !Target.m_pInstance || !Target.m_pInfo->m_pPropertyTable) return false;
        bool bFound = false;
        xproperty::settings::context Context;
        xproperty::sprop::collector(Target.m_pInstance, *Target.m_pInfo->m_pPropertyTable, Context, [&](const char* pPropertyName, xproperty::any&& Data, const xproperty::type::members&, bool, const void*) noexcept
        {
            if (bFound || Path != pPropertyName) return;
            bFound   = true;
            TypeGuid = Data.m_pType ? Data.m_pType->m_GUID : 0u;
            std::array<char, 256> Buffer{};
            const auto Len = FormatPropertyValue(Buffer, Data);
            Text.assign(Buffer.data(), Len > 0 ? static_cast<std::size_t>(Len) : 0);
        });
        return bFound;
    }

    //================================================================================================
    // GetProperty - the value of one property, and nothing else (DescribeEntity says every property of every component).
    //================================================================================================
    struct get_property_query_cmd : scene_query_command
    {
        get_property_query_cmd(xundo::system& System, void* pDataBase) noexcept : scene_query_command(System, "GetProperty", pDataBase) { RegisterArguments(); }
        const char* getCommandHelp() const noexcept override
        {
            return "Says the value of one property and nothing else. Usage: GetProperty -Scene hexguid -Id hexid -Component name|hex64 -Path property/path";
        }
        void RegisterArguments() noexcept override
        {
            m_hScene     = m_Parser.addOption("Scene",     "Scene guid, 16 hex digits",                       true, 1);
            m_hId        = m_Parser.addOption("Id",        "Entity permanent_id, 8 or 16 hex digits",               true, 1);
            m_hComponent = m_Parser.addOption("Component", "Component name (Transform) or type guid, 16 hex digits", true, 1);
            m_hPath      = m_Parser.addOption("Path",      "Property path",                                   true, 1);
        }
        std::string Query() noexcept override
        {
            auto SceneArg = m_Parser.getOptionArgAs<std::string>(m_hScene, 0);
            auto IdArg    = m_Parser.getOptionArgAs<std::string>(m_hId, 0);
            auto CompArg  = m_Parser.getOptionArgAs<std::string>(m_hComponent, 0);
            auto PathArg  = m_Parser.getOptionArgAs<std::string>(m_hPath, 0);
            if (std::holds_alternative<xerr>(SceneArg) || std::holds_alternative<xerr>(IdArg) || std::holds_alternative<xerr>(CompArg) || std::holds_alternative<xerr>(PathArg))
                return "GetProperty: bad arguments";
            const auto Comp = ParseComponentArg(SceneContext(), std::get<std::string>(CompArg));
            if (!Comp) return "GetProperty: unknown component";
            const auto Target = ResolvePropertyTarget(SceneContext(), ParseSceneGuid(std::get<std::string>(SceneArg)), ParseEntityId(std::get<std::string>(IdArg)), Comp);
            if (!Target.m_pInfo) return "GetProperty: target not found";
            std::uint32_t TypeGuid = 0;
            std::string   Text;
            if (!ReadPropertyText(Target, std::get<std::string>(PathArg), TypeGuid, Text)) return "GetProperty: no such property";
            return Text;
        }
        xcmdline::parser::handle m_hScene, m_hId, m_hComponent, m_hPath;
    };

    //================================================================================================
    // OverrideState - what the Inspector's override marker (>) says of a property that keeps its own override state (member_override_state: a Mesh's
    // material slots and parameters): whether it is overridden, whether a prefab is one of its levels, and each revert it offers - the label, and the
    // SetProperty that does it. The same callback the Inspector calls, with the same base (the prefab's member, for a prefab instance's entity).
    //================================================================================================
    struct override_state_query_cmd : scene_query_command
    {
        override_state_query_cmd(xundo::system& System, void* pDataBase) noexcept : scene_query_command(System, "OverrideState", pDataBase) { RegisterArguments(); }
        const char* getCommandHelp() const noexcept override
        {
            return "Says what the Inspector's override marker says of a property that keeps its own override state (a Mesh slot's Material, a row of its Parameters): Overridden, Prefab (whether a prefab is a level it inherits through), and each revert on offer with the property it sets and the value (do it with SetProperty). Usage: OverrideState -Scene hexguid -Id hexid -Component name|hex64 -Path property/path";
        }
        void RegisterArguments() noexcept override
        {
            m_hScene     = m_Parser.addOption("Scene",     "Scene guid, 16 hex digits",                               true, 1);
            m_hId        = m_Parser.addOption("Id",        "Entity permanent_id, 8 or 16 hex digits",                 true, 1);
            m_hComponent = m_Parser.addOption("Component", "Component name (Mesh) or type guid, 16 hex digits",       true, 1);
            m_hPath      = m_Parser.addOption("Path",      "Property path (Mesh/Slots[G:0]/Parameters[G:2], Mesh/Slots[G:0]/Material)", true, 1);
        }
        std::string Query() noexcept override
        {
            auto SceneArg = m_Parser.getOptionArgAs<std::string>(m_hScene, 0);
            auto IdArg    = m_Parser.getOptionArgAs<std::string>(m_hId, 0);
            auto CompArg  = m_Parser.getOptionArgAs<std::string>(m_hComponent, 0);
            auto PathArg  = m_Parser.getOptionArgAs<std::string>(m_hPath, 0);
            if (std::holds_alternative<xerr>(SceneArg) || std::holds_alternative<xerr>(IdArg) || std::holds_alternative<xerr>(CompArg) || std::holds_alternative<xerr>(PathArg))
                return "OverrideState: bad arguments";
            const auto Comp = ParseComponentArg(SceneContext(), std::get<std::string>(CompArg));
            if (!Comp) return "OverrideState: unknown component";
            const auto Target = ResolvePropertyTarget(SceneContext(), ParseSceneGuid(std::get<std::string>(SceneArg)), ParseEntityId(std::get<std::string>(IdArg)), Comp);
            if (!Target.m_pInfo || !Target.m_pInfo->m_pPropertyTable) return "OverrideState: target not found";
            const std::string Path = std::get<std::string>(PathArg);

            // the property (or the nearest one above it) that keeps its own state
            const xproperty::settings::member_override_state_t* pState = nullptr;
            std::size_t                                          Best   = 0;
            xproperty::settings::context                         Context;
            xproperty::sprop::collector(Target.m_pInstance, *Target.m_pInfo->m_pPropertyTable, Context, [&](const char* pName, xproperty::any&&, const xproperty::type::members& Member, bool, const void*) noexcept
            {
                const std::string_view Name = pName;
                const bool bAbove = Path == Name || (Path.size() > Name.size() && Path.starts_with(Name) && (Path[Name.size()] == '/' || Path[Name.size()] == '['));
                if (!bAbove || Name.size() < Best) return;
                if (const auto* p = Member.getUserData<xproperty::settings::member_override_state_t>()) { pState = p; Best = Name.size(); }
            }, true);
            if (pState == nullptr) return std::format("OverrideState: {} keeps no override state of its own (its prefab overrides: DescribePrefabOverrides)", Path);

            // its base: the prefab's member, as the Inspector's (entity_inspector_bridge::m_OnBaseInstance)
            void* pBase = nullptr;
            auto& GameMgr = World();
            if (auto Ctx = xscene::FindContainingPrefabInstance(GameMgr, Target.m_Entity); Ctx.m_pPI && !xlioncore::Ecs(GameMgr).EnsureLoadedPrefab(Ctx.m_pPI->m_PrefabInstance))
            {
                auto Base = xlioncore::Ecs(GameMgr).ResolveBakedPrefabMember(Ctx.m_pPI->m_PrefabInstance, Ctx.m_Member);
                if (Base.isValid() == false) Base = xlioncore::Ecs(GameMgr).ResolvePrefabMember(Ctx.m_pPI->m_PrefabInstance, Ctx.m_Member);
                if (const xecs::component::type::info* pI = nullptr; Base.isValid()) pBase = xlioncore::Ecs(GameMgr).ResolveComponent(Base, Target.m_pInfo->m_Guid, pI);
            }

            bool bOverridden = false;
            std::vector<xproperty::settings::member_override_state_t::revert> Choices;
            pState->m_pCallback(*Target.m_pInfo->m_pPropertyTable, Target.m_pInstance, pBase, Path, bOverridden, &Choices);
            std::string Out = std::format("OverrideState: {}\nOverridden={}\nPrefab={}\n", Path, bOverridden ? "true" : "false", pBase ? "true" : "false");
            for (const auto& R : Choices)
            {
                std::array<char, 256> Buffer{};
                const auto Len = FormatPropertyValue(Buffer, R.m_After);
                Out += std::format("Revert \"{}\": -Path {} -After \"{}\"\n", R.m_Label, R.m_Path, std::string(Buffer.data(), Len > 0 ? static_cast<std::size_t>(Len) : 0));
            }
            return Out;
        }
        xcmdline::parser::handle m_hScene, m_hId, m_hComponent, m_hPath;
    };

    struct set_property_cmd : scene_command
    {
        set_property_cmd(xundo::system& System, void* pDataBase) noexcept : scene_command(System, "SetProperty", pDataBase) { RegisterArguments(); }
        const char* getCommandHelp() const noexcept override
        {
            return "Sets one property to a new value (undoable, restores the previous value AND the prefab-override bookkeeping on Undo). Usage: SetProperty -Scene hexguid -Id hexid -Component hex64 -Path text -TypeGuid hex32 -Before text -After text";
        }
        void RegisterArguments() noexcept override
        {
            m_hScene     = m_Parser.addOption("Scene",     "Scene guid, 16 hex digits",              true, 1);
            m_hId        = m_Parser.addOption("Id",        "Entity permanent_id, 8 or 16 hex digits",      true, 1);
            m_hComponent = m_Parser.addOption("Component", "Component name (Transform) or type guid, 16 hex digits", true, 1);
            m_hPath      = m_Parser.addOption("Path",      "Property path",                  true, 1);
            m_hTypeGuid  = m_Parser.addOption("TypeGuid",  "Property value type guid, 8 hex digits (default: the property's own)", false, 1);
            m_hBefore    = m_Parser.addOption("Before",    "Previous value (default: the current one)",                           false, 1);
            m_hAfter     = m_Parser.addOption("After",     "New value",                      true, 1);
        }

        std::string Redo() noexcept override
        {
            auto SceneArg = m_Parser.getOptionArgAs<std::string>(m_hScene, 0);
            auto IdArg    = m_Parser.getOptionArgAs<std::string>(m_hId, 0);
            auto CompArg  = m_Parser.getOptionArgAs<std::string>(m_hComponent, 0);
            auto PathArg  = m_Parser.getOptionArgAs<std::string>(m_hPath, 0);
            auto TypeArg  = m_Parser.getOptionArgAs<std::string>(m_hTypeGuid, 0);
            auto AfterArg = m_Parser.getOptionArgAs<std::string>(m_hAfter, 0);
            if (std::holds_alternative<xerr>(SceneArg) || std::holds_alternative<xerr>(IdArg) || std::holds_alternative<xerr>(CompArg)
                || std::holds_alternative<xerr>(PathArg) || std::holds_alternative<xerr>(AfterArg))
                return "SetProperty: bad arguments";

            const auto SceneGuid = ParseSceneGuid(std::get<std::string>(SceneArg));
            const auto Id         = ParseEntityId(std::get<std::string>(IdArg));
            const auto CompGuid   = ParseComponentArg(SceneContext(), std::get<std::string>(CompArg));
            const auto Path       = std::get<std::string>(PathArg);
            auto       TypeGuid   = std::holds_alternative<xerr>(TypeArg) ? 0u : static_cast<std::uint32_t>(std::strtoul(std::get<std::string>(TypeArg).c_str(), nullptr, 16));
            const auto After      = std::get<std::string>(AfterArg);

            const auto Target = ResolvePropertyTarget(SceneContext(), SceneGuid, Id, CompGuid);
            if (!Target.m_pInfo) return "SetProperty: target not found";
            // The prefab instance component (a recipe and the prefab it names) is the editor's own bookkeeping, not a property to edit: the Inspector does not show it, and a value written here would
            // move the instance to another prefab (or abort). The prefab of an instance is shown read only. Every other component stays editable (Parent's Follow axes, ...).
            if (xecs::component::type::IsComponentType<xecs::editor::prefab_instance>(Target.m_pInfo)) return "SetProperty: the prefab instance is the editor's own bookkeeping, not a property to edit (the prefab of an instance cannot be changed)";
            if (std::holds_alternative<xerr>(TypeArg))                                   // the type of the property is the editor's to know
            {
                std::string CurrentValue;
                if (!ReadPropertyText(Target, Path, TypeGuid, CurrentValue)) return "SetProperty: no such property";
            }
            if (TypeGuid != 1)          // (a value that does not read as the type: refused, not set - setProperty aborted on it, C26 2026-11-09)
            {
                xproperty::any Check; std::string Copy = After;
                if (!xproperty::settings::StringToAny(Check, TypeGuid, std::span<char>(Copy.data(), Copy.size())))
                    return std::format("SetProperty: \"{}\" is not a value of the property's type ({:08X}) - e.g. a full guid is \"<instance hex>, <type hex>\"", After, TypeGuid);
            }

            SetLivePropertyValue(Target, Path, TypeGuid, After);
            RecordPropertyOverride(SceneContext(), Target, SceneGuid, Id, Path, After);

            // Demote-on-live-move only applies to Transform edits - see DemoteStaticIfPlaying's own
            // comment (xscene_command_context.h). A raw `Target.m_pInfo == &info_v<xlioncore::transform>`
            // pointer-identity check silently never matched here (confirmed live: two different
            // addresses, one in an exe range, one in a dll range - info_v<T> is a per-binary singleton,
            // see its own declaration comment in xecs_component_type.h), no-op'ing every
            // SetProperty-driven demote until fixed. IsComponentType<T>() is xECSV2's own sanctioned
            // replacement for exactly this - a runtime-discovered info* against a compile-time-known
            // T, by GUID instead of by address (see its own declaration comment, right next to info_v).
            if (xecs::component::type::IsComponentType<xlioncore::transform>(Target.m_pInfo))
            {
                DemoteStaticIfPlaying(SceneContext(), SceneGuid, Id);
                auto* pXform = reinterpret_cast<xlioncore::transform*>(Target.m_pInstance);
                TeleportDynamicIfPlaying(SceneContext(), SceneGuid, Id, pXform->m_Position, pXform->m_Rotation);
            }

            return {};
        }

        void BackupCurrenState(xundo::undo_file& File) noexcept override
        {
            auto SceneArg = m_Parser.getOptionArgAs<std::string>(m_hScene, 0);
            auto IdArg    = m_Parser.getOptionArgAs<std::string>(m_hId, 0);
            auto CompArg  = m_Parser.getOptionArgAs<std::string>(m_hComponent, 0);
            auto PathArg  = m_Parser.getOptionArgAs<std::string>(m_hPath, 0);
            auto TypeArg  = m_Parser.getOptionArgAs<std::string>(m_hTypeGuid, 0);
            auto BeforeArg = m_Parser.getOptionArgAs<std::string>(m_hBefore, 0);

            const std::uint64_t Scene    = std::holds_alternative<xerr>(SceneArg) ? 0 : std::strtoull(std::get<std::string>(SceneArg).c_str(), nullptr, 16);
            const xecs::scene::permanent_id Id        = std::holds_alternative<xerr>(IdArg) ? 0 : ParseEntityId(std::get<std::string>(IdArg));
            const std::uint64_t Component = std::holds_alternative<xerr>(CompArg) ? 0 : ParseComponentArg(SceneContext(), std::get<std::string>(CompArg));
            std::uint32_t       TypeGuid  = std::holds_alternative<xerr>(TypeArg) ? 0 : static_cast<std::uint32_t>(std::strtoul(std::get<std::string>(TypeArg).c_str(), nullptr, 16));
            const std::string   Path      = std::holds_alternative<xerr>(PathArg) ? std::string{} : std::get<std::string>(PathArg);
            std::string         Before    = std::holds_alternative<xerr>(BeforeArg) ? std::string{} : std::get<std::string>(BeforeArg);

            // What the person did not say, the editor knows: the type of the property and the value it has now (read here, before Redo changes it).
            if (std::holds_alternative<xerr>(TypeArg) || std::holds_alternative<xerr>(BeforeArg))
            {
                const auto SceneGuid = xecs::scene::guid{ .m_Instance = { Scene } };
                if (const auto Target = ResolvePropertyTarget(SceneContext(), SceneGuid, static_cast<xecs::scene::permanent_id>(Id), Component); Target.m_pInfo)
                {
                    std::uint32_t Found = 0; std::string Text;
                    if (ReadPropertyText(Target, Path, Found, Text))
                    {
                        if (std::holds_alternative<xerr>(TypeArg))   TypeGuid = Found;
                        if (std::holds_alternative<xerr>(BeforeArg)) Before   = Text;
                    }
                }
            }

            // Resolve the target and record whether an override already exists for THIS Path BEFORE
            // Redo() runs (xundo::system::Execute always calls BackupCurrenState before Redo - see
            // this struct's own top comment) - Undo needs this to tell "restore the override" apart
            // from "remove the override entirely" (see RemovePropertyOverride's own comment).
            bool bHadOverride = false;
            {
                const auto SceneGuid = xecs::scene::guid{ .m_Instance = { Scene } };
                if (const auto Target = ResolvePropertyTarget(SceneContext(), SceneGuid, static_cast<xecs::scene::permanent_id>(Id), Component); Target.m_pInfo)
                    bHadOverride = HasPropertyOverride(SceneContext(), Target.m_Entity, *Target.m_pInfo, Path);
            }

            File.Write(Scene);
            File.Write(Id);
            File.Write(Component);
            File.Write(TypeGuid);
            xeditor::WriteString(File, Path);
            xeditor::WriteString(File, Before);
            File.Write(bHadOverride);
        }

        void Undo(xundo::undo_file& File) noexcept override
        {
            std::uint64_t Scene = 0;     File.Read(Scene);
            xecs::scene::permanent_id Id = 0;        File.Read(Id);
            std::uint64_t Component = 0; File.Read(Component);
            std::uint32_t TypeGuid = 0;  File.Read(TypeGuid);
            const std::string Path   = xeditor::ReadString(File);
            const std::string Before = xeditor::ReadString(File);
            bool bHadOverride = false;   File.Read(bHadOverride);

            const auto SceneGuid = xecs::scene::guid{ .m_Instance = { Scene } };
            const auto Target = ResolvePropertyTarget(SceneContext(), SceneGuid, static_cast<xecs::scene::permanent_id>(Id), Component);
            if (!Target.m_pInfo) return;

            SetLivePropertyValue(Target, Path, TypeGuid, Before);
            if (bHadOverride)
                RecordPropertyOverride(SceneContext(), Target, SceneGuid, static_cast<xecs::scene::permanent_id>(Id), Path, Before);
            else
                // This SetProperty was the edit that FIRST overrode this property - Undo must remove
                // the override entirely (not merely restore it to the pre-edit value), so the property
                // goes back to genuinely inherited-from-prefab. Direct user report this fixes: "when I
                // override a property then I undo it... it needs to go back to a non-overwritten
                // property."
                RemovePropertyOverride(SceneContext(), Target, SceneGuid, static_cast<xecs::scene::permanent_id>(Id), Path);
        }

        xcmdline::parser::handle m_hScene, m_hId, m_hComponent, m_hPath, m_hTypeGuid, m_hBefore, m_hAfter;
    };

    //================================================================================================
    // RevertOverride - restore one property to the prefab base value and REMOVE the override entry.
    // Opposite bookkeeping from SetProperty: Redo removes the override (property becomes genuinely
    // inherited again); Undo restores the previous overridden value AND re-records the override.
    // Wired from entity_inspector_bridge::m_OnOverrideReset (xscene_entity_inspector_bridge.h) - the old
    // inline BeginEdit/setProperty/erase_if path bypassed the command bus (no Ctrl+Z).
    //================================================================================================
    struct revert_override_cmd : scene_command
    {
        revert_override_cmd(xundo::system& System, void* pDataBase) noexcept : scene_command(System, "RevertOverride", pDataBase) { RegisterArguments(); }
        const char* getCommandHelp() const noexcept override
        {
            return "Reverts one property override to the prefab base value (undoable). Usage: RevertOverride -Scene hexguid -Id hexid -Component hex64 -Path text -TypeGuid hex32 -Before text -After text";
        }
        void RegisterArguments() noexcept override
        {
            m_hScene     = m_Parser.addOption("Scene",     "Scene guid, 16 hex digits",              true, 1);
            m_hId        = m_Parser.addOption("Id",        "Entity permanent_id, 8 or 16 hex digits",      true, 1);
            m_hComponent = m_Parser.addOption("Component", "Component type guid, 16 hex digits",     true, 1);
            m_hPath      = m_Parser.addOption("Path",      "Property path",                  true, 1);
            m_hTypeGuid  = m_Parser.addOption("TypeGuid",  "Property value type guid, 8 hex digits", true, 1);
            m_hBefore    = m_Parser.addOption("Before",    "Overridden value before revert", true, 1);
            m_hAfter     = m_Parser.addOption("After",     "Prefab base value",              true, 1);
        }

        std::string Redo() noexcept override
        {
            auto SceneArg = m_Parser.getOptionArgAs<std::string>(m_hScene, 0);
            auto IdArg    = m_Parser.getOptionArgAs<std::string>(m_hId, 0);
            auto CompArg  = m_Parser.getOptionArgAs<std::string>(m_hComponent, 0);
            auto PathArg  = m_Parser.getOptionArgAs<std::string>(m_hPath, 0);
            auto TypeArg  = m_Parser.getOptionArgAs<std::string>(m_hTypeGuid, 0);
            auto AfterArg = m_Parser.getOptionArgAs<std::string>(m_hAfter, 0);
            if (std::holds_alternative<xerr>(SceneArg) || std::holds_alternative<xerr>(IdArg) || std::holds_alternative<xerr>(CompArg)
                || std::holds_alternative<xerr>(PathArg) || std::holds_alternative<xerr>(TypeArg) || std::holds_alternative<xerr>(AfterArg))
                return "RevertOverride: bad arguments";

            const auto SceneGuid = ParseSceneGuid(std::get<std::string>(SceneArg));
            const auto Id         = ParseEntityId(std::get<std::string>(IdArg));
            const auto CompGuid   = std::strtoull(std::get<std::string>(CompArg).c_str(), nullptr, 16);
            const auto Path       = std::get<std::string>(PathArg);
            const auto TypeGuid   = static_cast<std::uint32_t>(std::strtoul(std::get<std::string>(TypeArg).c_str(), nullptr, 16));
            const auto After      = std::get<std::string>(AfterArg);

            const auto Target = ResolvePropertyTarget(SceneContext(), SceneGuid, Id, CompGuid);
            if (!Target.m_pInfo) return "RevertOverride: target not found";

            SetLivePropertyValue(Target, Path, TypeGuid, After);
            RemovePropertyOverride(SceneContext(), Target, SceneGuid, Id, Path);
            return {};
        }

        void BackupCurrenState(xundo::undo_file& File) noexcept override
        {
            auto SceneArg  = m_Parser.getOptionArgAs<std::string>(m_hScene, 0);
            auto IdArg     = m_Parser.getOptionArgAs<std::string>(m_hId, 0);
            auto CompArg   = m_Parser.getOptionArgAs<std::string>(m_hComponent, 0);
            auto PathArg   = m_Parser.getOptionArgAs<std::string>(m_hPath, 0);
            auto TypeArg   = m_Parser.getOptionArgAs<std::string>(m_hTypeGuid, 0);
            auto BeforeArg = m_Parser.getOptionArgAs<std::string>(m_hBefore, 0);

            const std::uint64_t Scene     = std::holds_alternative<xerr>(SceneArg) ? 0 : std::strtoull(std::get<std::string>(SceneArg).c_str(), nullptr, 16);
            const xecs::scene::permanent_id Id        = std::holds_alternative<xerr>(IdArg) ? 0 : ParseEntityId(std::get<std::string>(IdArg));
            const std::uint64_t Component = std::holds_alternative<xerr>(CompArg) ? 0 : std::strtoull(std::get<std::string>(CompArg).c_str(), nullptr, 16);
            const std::uint32_t TypeGuid  = std::holds_alternative<xerr>(TypeArg) ? 0 : static_cast<std::uint32_t>(std::strtoul(std::get<std::string>(TypeArg).c_str(), nullptr, 16));
            const std::string   Path      = std::holds_alternative<xerr>(PathArg) ? std::string{} : std::get<std::string>(PathArg);
            const std::string   Before    = std::holds_alternative<xerr>(BeforeArg) ? std::string{} : std::get<std::string>(BeforeArg);

            File.Write(Scene);
            File.Write(Id);
            File.Write(Component);
            File.Write(TypeGuid);
            xeditor::WriteString(File, Path);
            xeditor::WriteString(File, Before);
        }

        void Undo(xundo::undo_file& File) noexcept override
        {
            std::uint64_t Scene = 0;     File.Read(Scene);
            xecs::scene::permanent_id Id = 0;        File.Read(Id);
            std::uint64_t Component = 0; File.Read(Component);
            std::uint32_t TypeGuid = 0;  File.Read(TypeGuid);
            const std::string Path   = xeditor::ReadString(File);
            const std::string Before = xeditor::ReadString(File);

            const auto SceneGuid = xecs::scene::guid{ .m_Instance = { Scene } };
            const auto Target = ResolvePropertyTarget(SceneContext(), SceneGuid, static_cast<xecs::scene::permanent_id>(Id), Component);
            if (!Target.m_pInfo) return;

            SetLivePropertyValue(Target, Path, TypeGuid, Before);
            RecordPropertyOverride(SceneContext(), Target, SceneGuid, static_cast<xecs::scene::permanent_id>(Id), Path, Before);
        }

        xcmdline::parser::handle m_hScene, m_hId, m_hComponent, m_hPath, m_hTypeGuid, m_hBefore, m_hAfter;
    };

    //================================================================================================
    // SnapshotEdit - an Inspector edit that touched several properties of one component at once (an
    // array insert, delete or reorder: the inspector's BeginEdit/CommitEdit bracket). The inspector
    // reports it as two whole-component text snapshots (xproperty::ui::undo::SnapshotToString); this
    // replays them. Same shape as the descriptor editor's own SnapshotEdit (xeditor_descriptor_editor.h).
    //================================================================================================
    struct snapshot_edit_cmd : scene_command
    {
        snapshot_edit_cmd(xundo::system& System, void* pDataBase) noexcept : scene_command(System, "SnapshotEdit", pDataBase) { RegisterArguments(); }
        const char* getCommandHelp() const noexcept override
        {
            return "Applies an Inspector snapshot edit to one component (undoable). Usage: SnapshotEdit -Scene hexguid -Id hexid -Component hex64 -Label text -Before text -After text";
        }
        void RegisterArguments() noexcept override
        {
            m_hScene     = m_Parser.addOption("Scene",     "Scene guid, 16 hex digits",          true, 1);
            m_hId        = m_Parser.addOption("Id",        "Entity permanent_id, 8 or 16 hex digits",  true, 1);
            m_hComponent = m_Parser.addOption("Component", "Component type guid, 16 hex digits", true, 1);
            m_hLabel     = m_Parser.addOption("Label",     "What the edit did",          true, 1);
            m_hBefore    = m_Parser.addOption("Before",    "State before",               true, 1);
            m_hAfter     = m_Parser.addOption("After",     "State after",                true, 1);
        }

        void Apply(xecs::scene::guid SceneGuid, xecs::scene::permanent_id Id, std::uint64_t Component, const std::string& Snapshot) noexcept
        {
            const auto Target = ResolvePropertyTarget(SceneContext(), SceneGuid, Id, Component);
            if (!Target.m_pInfo || !Target.m_pInstance) return;

            xproperty::settings::context Context;
            if (Target.m_pInfo->m_TypeID == xecs::component::type::id::SHARE)
            {
                // Never mutate an interned SHARE value in place - same copy-on-write as SetLivePropertyValue.
                std::vector<std::byte> Temp(Target.m_pInfo->m_Size);
                std::memcpy(Temp.data(), Target.m_pInstance, Target.m_pInfo->m_Size);
                xproperty::ui::undo::ApplySnapshotFromString(*Target.m_pInfo->m_pPropertyTable, Temp.data(), Snapshot, Context);
                World().ReinternShareComponent(Target.m_Entity, *Target.m_pInfo, Temp.data());
            }
            else
            {
                xproperty::ui::undo::ApplySnapshotFromString(*Target.m_pInfo->m_pPropertyTable, Target.m_pInstance, Snapshot, Context);
            }
            World().m_SceneMgr.MarkEntityDirty(SceneGuid, Id);
            State().m_bEntityInspectorDirty = true;
        }

        std::string Redo() noexcept override
        {
            auto SceneArg = m_Parser.getOptionArgAs<std::string>(m_hScene, 0);
            auto IdArg    = m_Parser.getOptionArgAs<std::string>(m_hId, 0);
            auto CompArg  = m_Parser.getOptionArgAs<std::string>(m_hComponent, 0);
            auto AfterArg = m_Parser.getOptionArgAs<std::string>(m_hAfter, 0);
            if (std::holds_alternative<xerr>(SceneArg) || std::holds_alternative<xerr>(IdArg) || std::holds_alternative<xerr>(CompArg) || std::holds_alternative<xerr>(AfterArg))
                return "SnapshotEdit: bad arguments";

            const auto SceneGuid = ParseSceneGuid(std::get<std::string>(SceneArg));
            const auto Id        = ParseEntityId(std::get<std::string>(IdArg));
            const auto Component = std::strtoull(std::get<std::string>(CompArg).c_str(), nullptr, 16);
            if (!ResolvePropertyTarget(SceneContext(), SceneGuid, Id, Component).m_pInfo) return "SnapshotEdit: target not found";

            Apply(SceneGuid, Id, Component, std::get<std::string>(AfterArg));
            return {};
        }

        void BackupCurrenState(xundo::undo_file& File) noexcept override
        {
            auto SceneArg  = m_Parser.getOptionArgAs<std::string>(m_hScene, 0);
            auto IdArg     = m_Parser.getOptionArgAs<std::string>(m_hId, 0);
            auto CompArg   = m_Parser.getOptionArgAs<std::string>(m_hComponent, 0);
            auto BeforeArg = m_Parser.getOptionArgAs<std::string>(m_hBefore, 0);

            File.Write(std::holds_alternative<xerr>(SceneArg) ? std::uint64_t{0} : std::strtoull(std::get<std::string>(SceneArg).c_str(), nullptr, 16));
            File.Write(std::holds_alternative<xerr>(IdArg)    ? xecs::scene::permanent_id{0} : ParseEntityId(std::get<std::string>(IdArg)));
            File.Write(std::holds_alternative<xerr>(CompArg)  ? std::uint64_t{0} : std::strtoull(std::get<std::string>(CompArg).c_str(), nullptr, 16));
            xeditor::WriteString(File, std::holds_alternative<xerr>(BeforeArg) ? std::string{} : std::get<std::string>(BeforeArg));
        }

        void Undo(xundo::undo_file& File) noexcept override
        {
            std::uint64_t Scene = 0;     File.Read(Scene);
            xecs::scene::permanent_id Id = 0;        File.Read(Id);
            std::uint64_t Component = 0; File.Read(Component);
            const std::string Before = xeditor::ReadString(File);
            Apply(xecs::scene::guid{ .m_Instance = { Scene } }, static_cast<xecs::scene::permanent_id>(Id), Component, Before);
        }

        xcmdline::parser::handle m_hScene, m_hId, m_hComponent, m_hLabel, m_hBefore, m_hAfter;
    };

    //================================================================================================
    // Property snapshots - lets any direct-manipulation tool (a viewport gizmo, a curve widget, ...)
    // mutate a live component freely during an interaction, then commit the net result as ordinary
    // SetProperty commands (one undo step via xeditor::RunGroup). Every leaf gets SetProperty's own
    // prefab-override bookkeeping, dirty marking and Undo - no tool-specific command needed.
    //================================================================================================
    struct property_snapshot_entry
    {
        std::string   m_Path;
        std::string   m_Value;
        std::uint32_t m_TypeGuid = 0;
    };
    using property_snapshot = std::vector<property_snapshot_entry>;

    inline property_snapshot SnapshotProperties(void* pInstance, const xproperty::type::object& Obj) noexcept
    {
        property_snapshot Out;
        xproperty::settings::context Context;
        xproperty::sprop::collector(pInstance, Obj, Context, [&](const char* pPath, xproperty::any&& Data, const xproperty::type::members&, bool, const void*) noexcept
        {
            std::array<char, 256> Buffer{};
            const auto Len = FormatPropertyValue(Buffer, Data);
            Out.push_back({ pPath, std::string(Buffer.data(), Len > 0 ? static_cast<std::size_t>(Len) : 0), Data.m_pType ? Data.m_pType->m_GUID : 0u });
        });
        return Out;
    }

    // SetProperty command strings for every leaf whose value differs between Before and After (matched
    // by path; array size markers and paths present on only one side are skipped - tools edit values,
    // not structure).
    inline std::vector<std::string> MakeSetPropertyCommands(xecs::scene::guid SceneGuid, xecs::scene::permanent_id Id, std::uint64_t ComponentGuid
        , const property_snapshot& Before, const property_snapshot& After) noexcept
    {
        std::vector<std::string> Cmds;
        for (const auto& A : After)
        {
            if (A.m_Path.ends_with("[]")) continue;
            const auto It = std::ranges::find(Before, A.m_Path, &property_snapshot_entry::m_Path);
            if (It == Before.end() || It->m_Value == A.m_Value) continue;
            Cmds.push_back(std::format("SetProperty -Scene {} -Id {} -Component {:016X} -Path {} -TypeGuid {:08X} -Before {} -After {}"
                , FormatSceneGuid(SceneGuid), FormatEntityId(Id), ComponentGuid
                , xeditor::Quote(A.m_Path), A.m_TypeGuid
                , xeditor::Quote(It->m_Value), xeditor::Quote(A.m_Value)));
        }
        return Cmds;
    }
}

#endif // XSCENE_COMMANDS_PROPERTY_EDIT_H
