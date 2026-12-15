#include <drogon/DrClassMap.h>
#include <drogon/DrObject.h>
#include <ultrantor/utils/Logger.h>

#include <shared_mutex>

using namespace drogon;

namespace drogon
{
namespace internal
{
static std::unordered_map<std::string, std::shared_ptr<DrObjectBase>> &
getObjsMap()
{
    static std::unordered_map<std::string, std::shared_ptr<DrObjectBase>>
        singleInstanceMap;
    return singleInstanceMap;
}

static std::mutex &getMapMutex()
{
    static std::mutex mtx;
    return mtx;
}

static std::shared_mutex &getRegistryMutex()
{
    static std::shared_mutex mtx;
    return mtx;
}

using FactoryPair = std::pair<DrAllocFunc, DrSharedAllocFunc>;
// Copies the factory pair under a shared lock so callers can invoke
// it after releasing the lock (factories may register classes).
static FactoryPair findFactories(
    const std::unordered_map<std::string, FactoryPair> &map,
    const std::string &className)
{
    std::shared_lock<std::shared_mutex> lock(getRegistryMutex());
    auto iter = map.find(className);
    return iter == map.end() ? FactoryPair{} : iter->second;
}

}
}

void DrClassMap::registerClass(const std::string &className,
                               const DrAllocFunc &func,
                               const DrSharedAllocFunc &sharedFunc)
{
    LOG_TRACE << "Register class:" << className;
    std::unique_lock<std::shared_mutex> lock(internal::getRegistryMutex());
    getMap().insert(
        std::make_pair(className, std::make_pair(func, sharedFunc)));
}

DrObjectBase *DrClassMap::newObject(const std::string &className)
{
    auto factories = internal::findFactories(getMap(), className);
    if (factories.first)
    {
        return factories.first();
    }
    else
        return nullptr;
}

std::shared_ptr<DrObjectBase> DrClassMap::newSharedObject(
    const std::string &className)
{
    auto factories = internal::findFactories(getMap(), className);
    if (factories.second)
        return factories.second();
    else if (factories.first)
        return std::shared_ptr<DrObjectBase>(factories.first());
    else
        return nullptr;
}

const std::shared_ptr<DrObjectBase> &DrClassMap::getSingleInstance(
    const std::string &className)
{
    auto &mtx = internal::getMapMutex();
    auto &singleInstanceMap = internal::getObjsMap();
    {
        std::lock_guard<std::mutex> lock(mtx);
        auto iter = singleInstanceMap.find(className);
        if (iter != singleInstanceMap.end())
            return iter->second;
    }
    auto factories = internal::findFactories(getMap(), className);
    // Create inside the singleton lock so concurrent first callers
    // cannot construct (and leak) duplicate instances. Factories are
    // plain make_shared<T>() allocations; a factory recursively
    // requesting a singleton would deadlock here, as it would have
    // recursed forever before.
    std::lock_guard<std::mutex> lock(mtx);
    auto iter = singleInstanceMap.find(className);
    if (iter != singleInstanceMap.end())
        return iter->second;
    std::shared_ptr<DrObjectBase> newObj;
    if (factories.second)
        newObj = factories.second();
    else if (factories.first)
        newObj = std::shared_ptr<DrObjectBase>(factories.first());
    auto ret = singleInstanceMap.insert(
        std::make_pair(className, std::move(newObj)));
    return ret.first->second;
}

void DrClassMap::setSingleInstance(const std::shared_ptr<DrObjectBase> &ins)
{
    if (!ins)
    {
        LOG_ERROR << "DrClassMap::setSingleInstance called with null";
        return;
    }
    auto &mtx = internal::getMapMutex();
    auto &singleInstanceMap = internal::getObjsMap();
    std::lock_guard<std::mutex> lock(mtx);
    singleInstanceMap[ins->className()] = ins;
}

std::vector<std::string> DrClassMap::getAllClassName()
{
    std::vector<std::string> ret;
    std::shared_lock<std::shared_mutex> lock(internal::getRegistryMutex());
    for (auto const &iter : getMap())
    {
        ret.push_back(iter.first);
    }
    return ret;
}

std::unordered_map<std::string, std::pair<DrAllocFunc, DrSharedAllocFunc>> &
DrClassMap::getMap()
{
    static std::unordered_map<std::string,
                              std::pair<DrAllocFunc, DrSharedAllocFunc>>
        map;
    return map;
}
