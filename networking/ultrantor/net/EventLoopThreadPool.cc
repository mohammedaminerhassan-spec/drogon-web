#include <ultrantor/net/EventLoopThreadPool.h>
#include <ultrantor/utils/ThreadAffinity.h>
#include <algorithm>
#include <charconv>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
using namespace ultrantor;

namespace
{
#if defined(__linux__)
std::vector<int> parseSysfsCpuList(std::string_view text)
{
    std::vector<int> cpus;
    std::size_t cursor = 0;
    while (cursor < text.size())
    {
        const std::size_t comma = text.find(',', cursor);
        const std::string_view item = text.substr(
            cursor,
            comma == std::string_view::npos ? text.size() - cursor
                                            : comma - cursor);
        if (item.empty())
            return {};
        const std::size_t dash = item.find('-');
        int first = 0;
        int last = 0;
        const auto firstText = item.substr(0, dash);
        const auto firstRes = std::from_chars(
            firstText.data(), firstText.data() + firstText.size(), first);
        if (firstRes.ec != std::errc{} ||
            firstRes.ptr != firstText.data() + firstText.size() || first < 0)
            return {};
        last = first;
        if (dash != std::string_view::npos)
        {
            const auto lastText = item.substr(dash + 1);
            const auto lastRes = std::from_chars(
                lastText.data(), lastText.data() + lastText.size(), last);
            if (lastText.empty() || lastRes.ec != std::errc{} ||
                lastRes.ptr != lastText.data() + lastText.size() ||
                last < first)
                return {};
        }
        if (last - first > 1000000)
            return {};
        for (int cpu = first; cpu <= last; ++cpu)
            cpus.push_back(cpu);
        if (comma == std::string_view::npos)
            break;
        if (comma + 1 == text.size())
            return {};
        cursor = comma + 1;
    }
    return cpus;
}

std::vector<int> numaInterleavedCpuIds()
{
    // Not const: the early return below must move, not copy, or GCC 13's
    // -Warray-bounds (with -Werror) flags a false positive in the inlined
    // vector copy constructor.
    auto allowed = onlineCpuIds();
    if (allowed.size() <= 1)
        return allowed;

    struct NodeCpus
    {
        unsigned int id{0};
        std::vector<int> cpus;
    };
    std::vector<NodeCpus> nodes;
    std::error_code ec;
    const std::filesystem::path sysfsRoot{"/sys/devices/system/node"};
    for (std::filesystem::directory_iterator it{sysfsRoot, ec}, end;
         !ec && it != end;
         it.increment(ec))
    {
        if (!it->is_directory(ec) || ec)
            continue;
        const std::string name = it->path().filename().string();
        if (name.size() <= 4 || name.compare(0, 4, "node") != 0)
            continue;
        unsigned int id = 0;
        const std::string_view digits{name.data() + 4, name.size() - 4};
        const auto parsed =
            std::from_chars(digits.data(), digits.data() + digits.size(), id);
        if (parsed.ec != std::errc{} ||
            parsed.ptr != digits.data() + digits.size())
            continue;
        std::ifstream input{it->path() / "cpulist"};
        std::string line;
        if (!std::getline(input, line))
            continue;
        auto cpus = parseSysfsCpuList(line);
        cpus.erase(std::remove_if(cpus.begin(),
                                  cpus.end(),
                                  [&allowed](int cpu) {
                                      return std::find(allowed.begin(),
                                                       allowed.end(),
                                                       cpu) == allowed.end();
                                  }),
                   cpus.end());
        std::sort(cpus.begin(), cpus.end());
        cpus.erase(std::unique(cpus.begin(), cpus.end()), cpus.end());
        if (!cpus.empty())
            nodes.push_back(NodeCpus{id, std::move(cpus)});
    }
    if (nodes.size() <= 1)
        return allowed;

    std::sort(nodes.begin(),
              nodes.end(),
              [](const NodeCpus &a, const NodeCpus &b) { return a.id < b.id; });

    std::vector<int> interleaved;
    interleaved.reserve(allowed.size());
    std::size_t depth = 0;
    for (;;)
    {
        bool any = false;
        for (const auto &node : nodes)
        {
            if (depth < node.cpus.size())
            {
                interleaved.push_back(node.cpus[depth]);
                any = true;
            }
        }
        if (!any)
            break;
        ++depth;
    }
    if (interleaved.empty())
        return allowed;
    return interleaved;
}
#endif

void assignCpusByIndex(
    const std::vector<std::shared_ptr<EventLoopThread>> &threads,
    const std::shared_ptr<const std::vector<int>> &mask)
{
    std::vector<int> cpus;
    if (mask && !mask->empty())
        cpus = *mask;
    else
#if defined(__linux__)
        cpus = numaInterleavedCpuIds();
#else
        cpus = onlineCpuIds();
#endif
    std::vector<int> valid;
    for (size_t i = 0; i < cpus.size(); ++i)
    {
        if (cpus[i] >= 0)
            valid.push_back(cpus[i]);
    }
    for (size_t i = 0; i < threads.size(); ++i)
    {
        if (valid.empty())
            threads[i]->setAssignedCpu(-1);
        else
            threads[i]->setAssignedCpu(valid[i % valid.size()]);
    }
}
void clearAssignedCpus(
    const std::vector<std::shared_ptr<EventLoopThread>> &threads)
{
    for (size_t i = 0; i < threads.size(); ++i)
    {
        threads[i]->setAssignedCpu(-1);
    }
}
}
EventLoopThreadPool::EventLoopThreadPool(size_t threadNum,
                                         const std::string &name)
    : loopIndex_(0)
{
    loopThreadVector_.reserve(threadNum);
    loopsCache_.reserve(threadNum);
    for (size_t i = 0; i < threadNum; ++i)
    {
        loopThreadVector_.emplace_back(std::make_shared<EventLoopThread>(name));
        loopsCache_.push_back(loopThreadVector_.back()->getLoop());
    }
}
void EventLoopThreadPool::start()
{
#if defined(__linux__)
    if (!cpuAffinityConfigured_.load(std::memory_order_relaxed) &&
        !affinityDisabledByEnvironment())
    {
        setCpuAffinity(true);
    }
#endif
    for (unsigned int i = 0; i < loopThreadVector_.size(); ++i)
    {
        loopThreadVector_[i]->run();
    }
}
void EventLoopThreadPool::wait()
{
    for (unsigned int i = 0; i < loopThreadVector_.size(); ++i)
    {
        loopThreadVector_[i]->wait();
    }
}
EventLoop *EventLoopThreadPool::getNextLoop()
{
    if (!loopsCache_.empty())
    {
        size_t index = loopIndex_.fetch_add(1, std::memory_order_relaxed);
        return loopsCache_[index % loopsCache_.size()];
    }
    return nullptr;
}
EventLoop *EventLoopThreadPool::getLoop(size_t id)
{
    if (id < loopsCache_.size())
        return loopsCache_[id];
    return nullptr;
}
void EventLoopThreadPool::setCpuAffinity(bool enable)
{
    cpuAffinityConfigured_.store(true, std::memory_order_relaxed);
    cpuAffinityEnabled_.store(enable, std::memory_order_relaxed);
    std::shared_ptr<const std::vector<int>> mask;
    {
        std::lock_guard<std::mutex> lk(cpuAffinityMutex_);
        mask = cpuAffinityMask_;
    }
    setEventLoopThreadAffinityConfig(enable, mask);
    if (enable)
        assignCpusByIndex(loopThreadVector_, mask);
    else
        clearAssignedCpus(loopThreadVector_);
}

void EventLoopThreadPool::setCpuAffinityMask(std::vector<int> cpus)
{
    auto mask =
        std::make_shared<const std::vector<int>>(std::move(cpus));
    {
        std::lock_guard<std::mutex> lk(cpuAffinityMutex_);
        cpuAffinityMask_ = mask;
    }
    setEventLoopThreadAffinityConfig(
        cpuAffinityEnabled_.load(std::memory_order_relaxed), mask);
    if (cpuAffinityEnabled_.load(std::memory_order_relaxed))
        assignCpusByIndex(loopThreadVector_, mask);
}

std::vector<EventLoop *> EventLoopThreadPool::getLoops() const
{
    return loopsCache_;
}