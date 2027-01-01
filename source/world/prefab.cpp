/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES =========================
#include "pch.h"
#include "prefab.h"
#include "entity.h"
#include "world.h"
#include "../file_system/file_system.h"
SP_WARNINGS_OFF
#include "../../third_party/pugixml/pugixml.hpp"
SP_WARNINGS_ON
//====================================

//= NAMESPACES =====
using namespace std;
//==================

namespace spartan
{
    namespace
    {
        // ids stored in a .prefab file would be shared by every instance, and id based lookups, deletes and clones would then hit all of them
        void assign_fresh_ids(pugi::xml_node node, unordered_map<uint64_t, uint64_t>& ids)
        {
            static atomic<uint64_t> counter = 0;
            if (string(node.name()) == "Entity")
            {
                pugi::xml_attribute id = node.attribute("id");
                const uint64_t old_id = id.as_ullong();
                if (!id)
                    id = node.append_attribute("id");
                const uint64_t new_id = SpartanObject().GetObjectId() ^ (++counter * 0x9E3779B97F4A7C15ull);
                id.set_value(new_id);
                if (old_id)
                    ids[old_id] = new_id;
            }
            for (pugi::xml_node child : node.children())
                assign_fresh_ids(child, ids);
        }

        void remap_entity_references(pugi::xml_node node, const unordered_map<uint64_t, uint64_t>& ids)
        {
            for (pugi::xml_attribute attribute : node.attributes())
            {
                const string name = attribute.name();
                if (name == "entity_id" || name.ends_with("_entity_id"))
                {
                    auto it = ids.find(attribute.as_ullong());
                    if (it != ids.end())
                        attribute.set_value(it->second);
                }
            }
            for (pugi::xml_node child : node.children())
                remap_entity_references(child, ids);
        }

        // A world places the same few hundred files thousands of times. While it builds them, every parsed file is kept
        // and handed to one user at a time, who gives its ids new values again before it builds anything.
        atomic<bool> parsed_kept = false;
        mutex parsed_mutex;
        unordered_map<string, unique_ptr<pugi::xml_document>> parsed;

        unique_ptr<pugi::xml_document> take_parsed(const string& file_path)
        {
            lock_guard lock(parsed_mutex);
            auto it = parsed.find(file_path);
            return it == parsed.end() ? nullptr : std::move(it->second);
        }

        void keep_parsed(const string& file_path, unique_ptr<pugi::xml_document>&& doc)
        {
            lock_guard lock(parsed_mutex);
            parsed[file_path] = std::move(doc);
        }
    }

    void Prefab::KeepParsedFiles(bool keep)
    {
        parsed_kept = keep;
        lock_guard lock(parsed_mutex);
        parsed.clear();
    }

    unordered_map<string, PrefabCreateFn>& Prefab::GetRegistry()
    {
        static unordered_map<string, PrefabCreateFn> registry;
        return registry;
    }

    void Prefab::Register(const string& type_name, PrefabCreateFn create_fn)
    {
        GetRegistry()[type_name] = create_fn;
        SP_LOG_INFO("Registered prefab type: %s", type_name.c_str());
    }

    Entity* Prefab::Create(pugi::xml_node& node, Entity* parent)
    {
        string type_name = node.attribute("type").as_string();
        if (type_name.empty())
        {
            SP_LOG_WARNING("Prefab node missing 'type' attribute");
            return nullptr;
        }

        auto& registry = GetRegistry();
        auto it = registry.find(type_name);
        if (it == registry.end())
        {
            SP_LOG_WARNING("Unknown prefab type: %s", type_name.c_str());
            return nullptr;
        }

        return it->second(node, parent);
    }

    bool Prefab::IsRegistered(const string& type_name)
    {
        return GetRegistry().find(type_name) != GetRegistry().end();
    }

    bool Prefab::SaveToFile(Entity* entity, const string& file_path)
    {
        if (!entity)
        {
            SP_LOG_WARNING("Cannot save null entity as prefab");
            return false;
        }

        // ensure the parent directory exists
        string directory = FileSystem::GetDirectoryFromFilePath(file_path);
        if (!directory.empty())
        {
            FileSystem::CreateDirectory_(directory);
        }

        pugi::xml_document doc;

        // declaration
        pugi::xml_node declaration = doc.append_child(pugi::node_declaration);
        declaration.append_attribute("version")  = "1.0";
        declaration.append_attribute("encoding") = "utf-8";

        // components and children are serialized by hand, Entity::Save early-returns for prefab entities
        pugi::xml_node prefab_node = doc.append_child("Prefab");
        prefab_node.append_attribute("name") = entity->GetObjectName().c_str();

        // save all components directly onto the prefab node
        for (const auto& component : entity->GetAllComponents())
        {
            if (component)
            {
                string type_name              = Component::TypeToString(component->GetType());
                pugi::xml_node component_node = prefab_node.append_child(type_name.c_str());
                component->Save(component_node);
            }
        }

        // save children as child entity nodes, a child that is no longer in the
        // world would be a freed pointer so it is compared by address, not by id
        // children created this frame are still pending and would read as stale
        World::ProcessPendingAdditions();
        const vector<Entity*>& live_entities = World::GetEntities();
        for (Entity* child : entity->GetChildren())
        {
            const bool child_is_live =
                child &&
                find(
                    live_entities.begin(),
                    live_entities.end(),
                    child
                ) != live_entities.end();
            if (!child_is_live)
            {
                SP_LOG_WARNING(
                    "Skipped a stale child while saving prefab: %s",
                    file_path.c_str()
                );
                continue;
            }

            if (child->IsTransient())
            {
                continue;
            }

            pugi::xml_node child_node = prefab_node.append_child("Entity");
            child->Save(child_node);
        }

        // write to disk
        if (!doc.save_file(file_path.c_str(), " ", pugi::format_indent | pugi::format_indent_attributes))
        {
            SP_LOG_ERROR("Failed to save prefab file: %s", file_path.c_str());
            return false;
        }

        SP_LOG_INFO("Saved prefab to: %s", file_path.c_str());
        return true;
    }

    bool Prefab::LoadFromFile(const string& file_path, Entity* parent, const pugi::xml_node* instance)
    {
        if (!parent)
        {
            SP_LOG_WARNING("Cannot load prefab into null parent entity");
            return false;
        }

        const bool keep                    = parsed_kept;
        unique_ptr<pugi::xml_document> doc = keep ? take_parsed(file_path) : nullptr;
        const bool first_use               = !doc;
        if (first_use)
        {
            if (!FileSystem::Exists(file_path))
            {
                SP_LOG_WARNING("Prefab file not found: %s", file_path.c_str());
                return false;
            }

            doc = make_unique<pugi::xml_document>();
            pugi::xml_parse_result result = doc->load_file(file_path.c_str());
            if (!result)
            {
                SP_LOG_ERROR("Failed to parse prefab file: %s (%s)", file_path.c_str(), result.description());
                return false;
            }
        }

        pugi::xml_node prefab_node = doc->child("Prefab");
        if (!prefab_node)
        {
            SP_LOG_ERROR("Prefab file missing <Prefab> root node: %s", file_path.c_str());
            return false;
        }

        // Remap the complete instance, including attachments inside prefab overrides.
        unordered_map<uint64_t, uint64_t> ids;
        assign_fresh_ids(prefab_node, ids);
        remap_entity_references(prefab_node, ids);

        // load components defined on the prefab node directly onto the parent entity
        bool reusable = keep;
        for (pugi::xml_node component_node = prefab_node.first_child(); component_node; component_node = component_node.next_sibling())
        {
            string type_name = component_node.name();
            if (type_name == "Entity" || type_name == "prefab_override")
            {
                continue;
            } // children and overrides are handled below

            // A file prefab can own a code factory's defaults. Instance attributes
            // customize behavior without duplicating its model and material setup.
            if (type_name == "prefab" && IsRegistered(component_node.attribute("type").as_string()))
            {
                reusable = false; // the node takes the attributes of this one instance
                if (instance)
                {
                    for (pugi::xml_attribute attribute : instance->attributes())
                    {
                        const string name = attribute.name();
                        if (name == "type" || name == "file")
                            continue;
                        pugi::xml_attribute target = component_node.attribute(attribute.name());
                        if (!target)
                            target = component_node.append_attribute(attribute.name());
                        target.set_value(attribute.value());
                    }
                }
                Create(component_node, parent);
                continue;
            }

            ComponentType type = Component::StringToType(type_name);
            if (type != ComponentType::Max)
            {
                if (Component* component = parent->AddComponent(type))
                {
                    component->Load(component_node);
                }
            }
        }

        // load child entities
        for (pugi::xml_node child_node = prefab_node.child("Entity"); child_node; child_node = child_node.next_sibling("Entity"))
        {
            Entity* child = World::CreateEntity();
            child->SetParent(parent);
            child->Load(child_node);
        }

        // overrides last, they target parts the code factory and the children above built
        for (pugi::xml_node override_node = prefab_node.child("prefab_override"); override_node; override_node = override_node.next_sibling("prefab_override"))
        {
            parent->ApplyPrefabOverride(override_node);
        }

        if (reusable)
        {
            keep_parsed(file_path, std::move(doc));
        }
        if (first_use)
        {
            SP_LOG_INFO("Loaded prefab from: %s", file_path.c_str());
        }
        return true;
    }

    vector<string> Prefab::GetRegisteredTypes()
    {
        vector<string> types;
        for (const auto& [name, fn] : GetRegistry())
        {
            types.push_back(name);
        }
        return types;
    }
}
