#include "YamlConfigAdapter.h"
#ifdef HAS_YAML_CPP
#include <yaml-cpp/yaml.h>
#endif
using namespace drogon;
#ifdef HAS_YAML_CPP
namespace YAML
{
static bool yaml2json(const Node &node, JsonValue &jsonValue)
{
    if (node.IsNull())
    {
        return false;
    }
    else if (node.IsScalar())
    {
        if (node.Tag() != "!")
        {
            try
            {
                jsonValue = node.as<int64_t>();
                return true;
            }
            catch (const YAML::BadConversion &e)
            {
            }
            try
            {
                jsonValue = node.as<double>();
                return true;
            }
            catch (const YAML::BadConversion &e)
            {
            }
            try
            {
                jsonValue = node.as<bool>();
                return true;
            }
            catch (const YAML::BadConversion &e)
            {
            }
        }

        JsonValue v(node.Scalar());
        jsonValue.swapPayload(v);
        return true;
    }
    else if (node.IsSequence())
    {
        for (std::size_t i = 0; i < node.size(); i++)
        {
            JsonValue v;
            if (yaml2json(node[i], v))
            {
                jsonValue.append(v);
            }
            else
            {
                return false;
            }
        }

        return true;
    }
    else if (node.IsMap())
    {
        for (YAML::const_iterator it = node.begin(); it != node.end(); ++it)
        {
            JsonValue v;
            if (yaml2json(it->second, v))
            {
                jsonValue[it->first.Scalar()] = v;
            }
            else
            {
                return false;
            }
        }

        return true;
    }

    return false;
}

template <>
struct convert<JsonValue>
{
    static bool decode(const Node &node, JsonValue &rhs)
    {
        return yaml2json(node, rhs);
    };
};
}

#endif
JsonValue YamlConfigAdapter::getJson(
    [[maybe_unused]] const std::string &content) const
    noexcept(false)
{
// Must match the #ifdef guard above: CMake defines HAS_YAML_CPP without a
// value (-DHAS_YAML_CPP), so `#if HAS_YAML_CPP` would evaluate to 0 and the
// YAML parser would be dead even when yaml-cpp is installed and linked.
#ifdef HAS_YAML_CPP
    YAML::Node config = YAML::Load(content);
    if (!config.IsNull())
    {
        return config.as<JsonValue>();
    }
    else
        return JsonValue();
#else
    throw std::runtime_error("please install yaml-cpp library");
#endif
}

std::vector<std::string> YamlConfigAdapter::getExtensions() const
{
    return {"yaml", "yml"};
}
