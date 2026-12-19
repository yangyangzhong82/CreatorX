#include "I18n/Errors.h"
#include "exec/JobScheduler.h"

#include "mod/Global.h"

#include "ll/api/event/EventBus.h"
#include "ll/api/event/world/ServerLevelTickEvent.h"
#include "ll/api/service/Bedrock.h"
#include "mc/network/packet/SetTitlePacket.h"
#include "mc/world/actor/player/Player.h"
#include "mc/world/level/Level.h"
#include "mc/world/level/dimension/Dimension.h"

#include <algorithm>
#include <cmath>
#include <exception>
#include <vector>

namespace creatorx::exec {
namespace {

struct Running {
    mce::UUID                             owner;
    std::optional<mce::UUID>              requester;
    std::unique_ptr<Job>                  job;
    std::chrono::steady_clock::time_point started;
};

std::vector<Running>   jobs;
ll::event::ListenerPtr tickListener;
int                    progressTicks = 0;

Player* playerOf(std::optional<mce::UUID> const& uuid) {
    if (!uuid) return nullptr;
    auto level = ll::service::getLevel();
    return level ? level->getPlayer(*uuid) : nullptr;
}

std::string formatCount(std::uint64_t value) {
    if (value >= 1000000) return fmt::format("{:.1f}M", double(value) / 1e6);
    if (value >= 10000) return fmt::format("{:.1f}K", double(value) / 1e3);
    return std::to_string(value);
}

void showProgress(Running const& running) {
    auto* player = playerOf(running.requester);
    if (!player) return;
    auto total   = std::max<std::uint64_t>(running.job->total(), 1);
    auto done    = std::min(running.job->progress(), total);
    auto elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - running.started).count();
    auto eta     = done ? elapsed * double(total - done) / double(done) : 0.0;
    auto text    = tr("job.progress", done * 100 / total, formatCount(done), formatCount(total), int(std::ceil(eta)));
    SetTitlePacket packet(SetTitlePacketPayload::TitleType::Actionbar, text, std::nullopt);
    packet.sendTo(*player);
}

std::string jobException() {
    try {
        throw;
    } catch (std::exception const&) {
        return currentErrorMessage();
    } catch (...) {
        return std::string(tr("job.unknown_error"));
    }
}

std::unique_ptr<Job> finishJob(Running& running, JobEnd end) {
    auto* player = playerOf(running.requester);
    try {
        running.job->finish(player, end);
        if (end == JobEnd::completed) return running.job->next();
    } catch (...) {
        auto message = jobException();
        logger.error(message);
        if (player) player->sendMessage(message);
    }
    return nullptr;
}

void tick(Level& level) {
    if (jobs.empty()) return;
    auto const share = jobs.size();
    auto const units = std::max<std::uint64_t>(config.performance.blocksPerTick / share, 1);
    auto const time  = std::chrono::microseconds(
        std::max<std::int64_t>(std::int64_t(config.performance.tickBudgetMs * 1000.0 / double(share)), 100)
    );
    for (size_t i = 0; i < jobs.size();) {
        auto state = jobs[i].job->runSafely(level, Budget{units, std::chrono::steady_clock::now() + time});
        if (state == JobState::running) {
            ++i;
            continue;
        }
        auto finished = std::move(jobs[i]);
        jobs.erase(jobs.begin() + std::ptrdiff_t(i));
        auto end = state == JobState::done ? JobEnd::completed : JobEnd::failed;
        if (auto next = finishJob(finished, end)) {
            jobs.insert(jobs.begin() + std::ptrdiff_t(i), Running{finished.owner, finished.requester, std::move(next), finished.started});
            ++i;
        }
    }
    if (++progressTicks >= 20) {
        progressTicks = 0;
        for (auto const& running : jobs) showProgress(running);
    }
}

} // namespace

JobState Job::runSafely(Level& level, Budget const& budget) {
    try {
        return run(level, budget);
    } catch (...) {
        mError = jobException();
        logger.error(mError);
        return JobState::failed;
    }
}

BlockSource* regionOf(Level& level, int dimension) {
    auto target = level.getDimension(DimensionType(dimension)).lock();
    return target ? &target->getBlockSourceFromMainChunkSource() : nullptr;
}

bool canSubmit(mce::UUID const& uuid, std::string& error) {
    if (hasJob(uuid)) {
        error = tr("job.busy");
        return false;
    }
    if (jobs.size() >= std::max(config.performance.maxConcurrentJobs, 1u)) {
        error = tr("job.server_busy");
        return false;
    }
    return true;
}

bool submitJob(Player& player, std::unique_ptr<Job> job, std::string& error, std::optional<mce::UUID> owner) {
    return submitJob(owner.value_or(player.getUuid()), player.getUuid(), std::move(job), error);
}

bool submitJob(mce::UUID owner, std::optional<mce::UUID> requester, std::unique_ptr<Job> job, std::string& error) {
    if (!canSubmit(owner, error)) return false;
    if (requester && *requester != owner && !canSubmit(*requester, error)) return false;
    jobs.push_back({owner, requester, std::move(job), std::chrono::steady_clock::now()});
    return true;
}

bool hasJob(mce::UUID const& uuid) {
    return std::ranges::any_of(jobs, [&](Running const& running) { return running.owner == uuid || running.requester==uuid; });
}

std::optional<unsigned> jobPercent(mce::UUID const& uuid) {
    auto it = std::ranges::find_if(jobs, [&](Running const& running) { return running.owner == uuid || running.requester==uuid; });
    if (it == jobs.end()) return std::nullopt;
    auto total = std::max<std::uint64_t>(it->job->total(), 1);
    return unsigned(std::min(it->job->progress(), total) * 100 / total);
}

static bool cancelJob(std::vector<Running>::iterator it) {
    if (it == jobs.end()) return false;
    auto cancelled = std::move(*it);
    jobs.erase(it);
    finishJob(cancelled, JobEnd::cancelled);
    return true;
}

bool cancelJob(mce::UUID const& uuid) {
    return cancelJob(std::ranges::find_if(jobs, [&](Running const& running) {
        return running.owner == uuid || running.requester == uuid;
    }));
}

bool cancelRequestedJob(mce::UUID const& uuid) {
    return cancelJob(std::ranges::find(jobs, std::optional{uuid}, &Running::requester));
}

void enableScheduler() {
    tickListener = ll::event::EventBus::getInstance().emplaceListener<ll::event::ServerLevelTickEvent>(
        [](ll::event::ServerLevelTickEvent& event) { tick(event.level()); }
    );
}

void disableScheduler() {
    if (tickListener) ll::event::EventBus::getInstance().removeListener(tickListener);
    tickListener.reset();
    while (!jobs.empty()) cancelJob(jobs.front().owner);
}

} // namespace creatorx::exec
