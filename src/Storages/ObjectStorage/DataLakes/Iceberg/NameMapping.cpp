#include <Storages/ObjectStorage/DataLakes/Iceberg/NameMapping.h>


#include <Common/Exception.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/Constant.h>

#include <Poco/JSON/Parser.h>
#include <Poco/JSON/Stringifier.h>

#include <fmt/format.h>

#include <sstream>

namespace DB
{

namespace ErrorCodes
{
extern const int ICEBERG_SPECIFICATION_VIOLATION;
}

namespace Iceberg
{

namespace
{

constexpr auto name_mapping_names = "names";
constexpr auto name_mapping_field_id = "field-id";
constexpr auto name_mapping_fields = "fields";

String stringifyMapping(const Poco::JSON::Array::Ptr & mapping)
{
    std::ostringstream oss; // STYLE_CHECK_ALLOW_STD_STRING_STREAM
    Poco::JSON::Stringifier::stringify(mapping, oss, /* indent */ 0);
    String result = oss.str();
    /// Same as `stringifyJSON` of the Iceberg writes: do not leave escaped slashes in the metadata.
    for (size_t pos = result.find("\\/"); pos != String::npos; pos = result.find("\\/", pos))
        result.erase(pos, 1);
    return result;
}

[[noreturn]] void throwMalformedNameMapping(const String & reason)
{
    throw Exception(
        ErrorCodes::ICEBERG_SPECIFICATION_VIOLATION, "The `{}` property of the Iceberg table is malformed: {}", name_mapping_property, reason);
}

/// A name mapping is an array of entries: `{"field-id": <integer, optional>, "names": [<string>...], "fields": [<entry>...] (optional)}`.
void validateMappingArray(const Poco::JSON::Array::Ptr & entries, const String & path)
{
    for (unsigned i = 0; i < entries->size(); ++i)
    {
        const String entry_path = fmt::format("{}[{}]", path, i);
        const auto entry_var = entries->get(i);
        if (entry_var.type() != typeid(Poco::JSON::Object::Ptr))
            throwMalformedNameMapping(fmt::format("{} must be a JSON object", entry_path));
        const auto & entry = entry_var.extract<Poco::JSON::Object::Ptr>();

        if (entry->has(name_mapping_field_id) && !entry->isNull(name_mapping_field_id))
        {
            const auto field_id = entry->get(name_mapping_field_id);
            if (!field_id.isInteger())
                throwMalformedNameMapping(fmt::format("`{}` of {} must be an integer", name_mapping_field_id, entry_path));
        }

        if (!entry->has(name_mapping_names) || entry->isNull(name_mapping_names))
            throwMalformedNameMapping(fmt::format("{} has no `{}`", entry_path, name_mapping_names));
        const auto names_var = entry->get(name_mapping_names);
        if (names_var.type() != typeid(Poco::JSON::Array::Ptr))
            throwMalformedNameMapping(fmt::format("`{}` of {} must be an array", name_mapping_names, entry_path));
        for (const auto & name : *names_var.extract<Poco::JSON::Array::Ptr>())
            if (!name.isString())
                throwMalformedNameMapping(fmt::format("`{}` of {} must have only strings", name_mapping_names, entry_path));

        if (entry->has(name_mapping_fields) && !entry->isNull(name_mapping_fields))
        {
            const auto fields_var = entry->get(name_mapping_fields);
            if (fields_var.type() != typeid(Poco::JSON::Array::Ptr))
                throwMalformedNameMapping(fmt::format("`{}` of {} must be an array", name_mapping_fields, entry_path));
            validateMappingArray(fields_var.extract<Poco::JSON::Array::Ptr>(), entry_path + "." + name_mapping_fields);
        }
    }
}

Poco::JSON::Array::Ptr parseMappingArray(const String & json)
{
    Poco::Dynamic::Var parsed;
    try
    {
        parsed = Poco::JSON::Parser().parse(json);
    }
    catch (const Poco::Exception & e)
    {
        throwMalformedNameMapping(fmt::format("not valid JSON: {}", e.displayText()));
    }
    if (parsed.type() != typeid(Poco::JSON::Array::Ptr))
        throwMalformedNameMapping("it must be a JSON array");
    auto result = parsed.extract<Poco::JSON::Array::Ptr>();
    validateMappingArray(result, "$");
    return result;
}

bool hasName(const Poco::JSON::Array::Ptr & names, const String & name)
{
    for (unsigned i = 0; i < names->size(); ++i)
        if (names->getElement<String>(i) == name)
            return true;
    return false;
}

/// `field-id` is optional: the fields of imported files that are not in the Iceberg schema have none.
std::optional<Int64> getFieldId(const Poco::JSON::Object::Ptr & entry)
{
    if (!entry->has(name_mapping_field_id) || entry->isNull(name_mapping_field_id))
        return std::nullopt;
    return entry->getValue<Int64>(name_mapping_field_id);
}

/// Removes `name` from the names of `entry`. Returns whether it was there.
bool removeName(const Poco::JSON::Object::Ptr & entry, const String & name)
{
    auto names = entry->getArray(name_mapping_names);
    if (!names)
        return false;
    bool removed = false;
    for (auto i = static_cast<unsigned>(names->size()); i > 0; --i)
    {
        if (names->getElement<String>(i - 1) == name)
        {
            names->remove(i - 1);
            removed = true;
        }
    }
    return removed;
}

/// Adds to `existing` what `desired` has and `existing` lacks. Returns whether `existing` changed.
bool mergeMappingArrays(Poco::JSON::Array::Ptr existing, const Poco::JSON::Array::Ptr & desired)
{
    bool changed = false;
    for (unsigned d = 0; d < desired->size(); ++d)
    {
        auto desired_entry = desired->getObject(d);
        const auto field_id = getFieldId(desired_entry);

        Poco::JSON::Object::Ptr existing_entry;
        for (unsigned e = 0; e < existing->size(); ++e)
        {
            auto candidate = existing->getObject(e);
            if (getFieldId(candidate) == field_id)
            {
                existing_entry = candidate;
                break;
            }
        }

        if (!existing_entry)
        {
            existing->add(desired_entry);
            changed = true;
            continue;
        }

        auto existing_names = existing_entry->getArray(name_mapping_names);
        if (!existing_names)
        {
            existing_names = new Poco::JSON::Array;
            existing_entry->set(name_mapping_names, existing_names);
        }
        auto desired_names = desired_entry->getArray(name_mapping_names);
        for (unsigned n = 0; n < desired_names->size(); ++n)
        {
            const auto name = desired_names->getElement<String>(n);
            if (!hasName(existing_names, name))
            {
                existing_names->add(name);
                changed = true;
            }
        }

        if (auto desired_fields = desired_entry->getArray(name_mapping_fields))
        {
            auto existing_fields = existing_entry->getArray(name_mapping_fields);
            if (!existing_fields)
            {
                existing_entry->set(name_mapping_fields, desired_fields);
                changed = true;
            }
            else if (mergeMappingArrays(existing_fields, desired_fields))
            {
                changed = true;
            }
        }
    }

    /// A name belongs to one field of a level. A renamed or added field takes its name from the field that had it
    /// before (e.g. a dropped column of that name), like `MappingUtil.update` of iceberg-java does: its readers
    /// reject a mapping that lists a name twice in a level.
    for (unsigned d = 0; d < desired->size(); ++d)
    {
        auto desired_entry = desired->getObject(d);
        const auto field_id = getFieldId(desired_entry);
        auto desired_names = desired_entry->getArray(name_mapping_names);
        for (unsigned e = 0; e < existing->size(); ++e)
        {
            auto entry = existing->getObject(e);
            if (getFieldId(entry) == field_id)
                continue;
            for (unsigned n = 0; n < desired_names->size(); ++n)
                if (removeName(entry, desired_names->getElement<String>(n)))
                    changed = true;
        }
    }
    return changed;
}

Poco::JSON::Array::Ptr buildSchemaMappingArray(const Poco::JSON::Array::Ptr & schema_fields)
{
    Poco::JSON::Object::Ptr schema_as_struct = new Poco::JSON::Object;
    schema_as_struct->set(f_type, "struct");
    schema_as_struct->set(f_fields, schema_fields);
    return buildNameMappingOfType(Poco::Dynamic::Var(schema_as_struct));
}

void fillNameMappingNodes(const Poco::JSON::Array::Ptr & array, NameMappingNode & parent)
{
    parent.fields.reserve(array->size());
    for (unsigned i = 0; i < array->size(); ++i)
    {
        auto entry = array->getObject(i);
        NameMappingNode & node = parent.fields.emplace_back();
        node.field_id = getFieldId(entry);
        if (auto nested = entry->getArray(name_mapping_fields))
            fillNameMappingNodes(nested, node);
    }
    for (unsigned i = 0; i < array->size(); ++i)
    {
        if (auto names = array->getObject(i)->getArray(name_mapping_names))
            for (unsigned n = 0; n < names->size(); ++n)
            {
                const auto name = names->getElement<String>(n);
                parent.fields[i].names.push_back(name);
                /// With a name listed twice, the first field wins.
                parent.field_by_name.emplace(name, i);
            }
    }
}

}

Poco::JSON::Array::Ptr buildNameMappingOfType(const Poco::Dynamic::Var & type_var)
{
    if (type_var.isString())
        return nullptr;

    const auto & type_obj = type_var.extract<Poco::JSON::Object::Ptr>();
    const String kind = type_obj->getValue<String>(f_type);

    auto make_entry = [](Int64 id, const String & name, const Poco::JSON::Array::Ptr & nested)
    {
        Poco::JSON::Object::Ptr entry = new Poco::JSON::Object;
        entry->set(name_mapping_field_id, id);
        Poco::JSON::Array::Ptr names = new Poco::JSON::Array;
        names->add(name);
        entry->set(name_mapping_names, names);
        if (nested)
            entry->set(name_mapping_fields, nested);
        return entry;
    };

    Poco::JSON::Array::Ptr result = new Poco::JSON::Array;
    if (kind == "struct")
    {
        for (const auto & nested_var : *type_obj->getArray(f_fields))
        {
            const auto & nested = nested_var.extract<Poco::JSON::Object::Ptr>();
            result->add(make_entry(
                nested->getValue<Int64>(f_id), nested->getValue<String>(f_name), buildNameMappingOfType(nested->get(f_type))));
        }
    }
    else if (kind == "list")
    {
        result->add(make_entry(type_obj->getValue<Int64>(f_element_id), "element", buildNameMappingOfType(type_obj->get(f_element))));
    }
    else if (kind == "map")
    {
        result->add(make_entry(type_obj->getValue<Int64>(f_key_id), "key", buildNameMappingOfType(type_obj->get(f_key))));
        result->add(make_entry(type_obj->getValue<Int64>(f_value_id), "value", buildNameMappingOfType(type_obj->get(f_value))));
    }
    else
    {
        return nullptr;
    }
    return result;
}

String buildNameMapping(const Poco::JSON::Array::Ptr & schema_fields)
{
    return stringifyMapping(buildSchemaMappingArray(schema_fields));
}

std::optional<String> mergeSchemaIntoNameMapping(const String & existing_mapping, const Poco::JSON::Array::Ptr & schema_fields)
{
    auto existing = parseMappingArray(existing_mapping);
    if (!mergeMappingArrays(existing, buildSchemaMappingArray(schema_fields)))
        return std::nullopt;
    return stringifyMapping(existing);
}

std::optional<String> updateNameMappingProperty(const Poco::JSON::Object::Ptr & metadata, const Poco::JSON::Array::Ptr & schema_fields)
{
    if (!metadata->has(f_properties) || metadata->isNull(f_properties))
        return std::nullopt;
    auto properties = metadata->getObject(f_properties);
    if (!properties->has(name_mapping_property))
        return std::nullopt;

    auto updated = mergeSchemaIntoNameMapping(properties->getValue<String>(name_mapping_property), schema_fields);
    if (updated)
        properties->set(name_mapping_property, *updated);
    return updated;
}

NameMappingPtr parseNameMapping(const String & name_mapping_json)
{
    auto root = std::make_shared<NameMappingNode>();
    fillNameMappingNodes(parseMappingArray(name_mapping_json), *root);
    return root;
}

NameMappingPtr MetadataNameMapping::get() const
{
    /// If parsing throws, the flag stays unset, and the next caller gets the same exception.
    std::call_once(parse_once, [this] { parsed = parseNameMapping(json); });
    return parsed;
}

MetadataNameMappingPtr getMetadataNameMapping(const Poco::JSON::Object::Ptr & metadata_object)
{
    if (!metadata_object->has(f_properties) || metadata_object->isNull(f_properties))
        return nullptr;
    auto properties = metadata_object->getObject(f_properties);
    if (!properties->has(name_mapping_property))
        return nullptr;
    auto json = properties->getValue<String>(name_mapping_property);
    if (json.empty())
        return nullptr;
    return std::make_shared<const MetadataNameMapping>(std::move(json));
}

}
}
