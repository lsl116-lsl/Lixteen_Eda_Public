#pragma once

#include <algorithm>
#include <chrono>
#include <deque>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

namespace lixteen::library::lcsc_detail
{
// Keep only successfully converted raw CAD responses for this session. Reparse
// against the current DB/options each time. No stock, prices, auth or errors.
class CadSessionCache
{
    using Clock = std::chrono::steady_clock;
public:
    struct Payload
    {
        std::string component, step, obj;
        std::size_t bytes() const { return component.size()+step.size()+obj.size(); }
    };

    std::optional<Payload> Get(const std::string& code, bool needModel)
    {
        std::lock_guard lock(mutex);
        for (auto& item : entries)
            if (item.code == code && item.expires > Clock::now() && (!needModel || item.withModel))
                return item.payload;
        return {};
    }

    void Put(const std::string& code, bool withModel, Payload payload)
    {
        if (payload.component.empty() || payload.bytes() > limit) return;
        std::lock_guard lock(mutex);
        for (auto it = entries.begin(); it != entries.end(); )
        {
            if (it->code == code || it->expires <= Clock::now())
            {
                size -= it->payload.bytes();
                it = entries.erase(it);
            }
            else ++it;
        }
        while (size + payload.bytes() > limit || entries.size() >= 128)
        {
            size -= entries.front().payload.bytes();
            entries.pop_front();
        }
        entries.push_back({code, withModel, Clock::now()+std::chrono::minutes(30), std::move(payload)});
        size += entries.back().payload.bytes();
    }

private:
    struct Entry { std::string code; bool withModel; Clock::time_point expires; Payload payload; };
    static constexpr std::size_t limit = 64u * 1024u * 1024u;
    std::deque<Entry> entries;
    std::mutex mutex;
    std::size_t size = 0;
};

// Single in-flight request per service. A refusal is never retried automatically.
// Threads already queued behind it observe the same pause, including the other dialog.
class ServiceRequests
{
    using Clock = std::chrono::steady_clock;
    std::mutex mutex;
    Clock::time_point next{}, resume{};
    int lastRefusal = 0;

public:
    template<class Send>
    auto Run(const std::string& service, std::chrono::milliseconds spacing, Send send) -> decltype(send())
    {
        using namespace std::chrono;
        std::lock_guard lock(mutex);
        const auto now = Clock::now();
        if (resume > now)
        {
            decltype(send()) result;
            result.status_code = lastRefusal;
            result.error = service + " 上次返回 HTTP " + std::to_string(lastRefusal) +
                           "，暂停请求，剩余 " + std::to_string(ceil<seconds>(resume-now).count()) + " 秒";
            return result;
        }
        if (now < next) std::this_thread::sleep_until(next);
        next = Clock::now() + spacing;
        auto result = send();
        if (result.status_code == 403 || result.status_code == 429)
        {
            lastRefusal = result.status_code;
            auto delay = std::max(seconds(120), result.retry_after);
            resume = Clock::now() + delay;
            result.error = service + " HTTP " + std::to_string(lastRefusal) +
                (lastRefusal == 403 ? " 服务拒绝访问" : " 请求过于频繁") +
                "，暂停 " + std::to_string(delay.count()) + " 秒，未自动重试";
        }
        return result;
    }
};
}
