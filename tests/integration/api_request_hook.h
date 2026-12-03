/**
 * @file
 * @brief Helpers for the tests that intercept API requests through
 * globalMegaTestHooks.onHttpReqPost: installing the hook for a scope, inspecting the commands of a
 * request payload, and answering requests with a simulated error.
 *
 * These utilities extend the ones defined in the more general level for the tests
 * (sdk_test_utils.h) so the namespace is extended (sdk_test).
 */

#ifndef INCLUDE_INTEGRATION_API_REQUEST_HOOK_H_
#define INCLUDE_INTEGRATION_API_REQUEST_HOOK_H_

#include "mega/testhooks.h"

#ifdef MEGASDK_DEBUG_TEST_HOOKS_ENABLED

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace sdk_test
{

/**
 * @brief The commands of an API request, i.e. the top level objects of its "[{...},{...}]" payload.
 *
 * Each command is returned without its enclosing braces, so it starts with its own first argument.
 */
std::vector<std::string> splitApiCommands(const std::string& payload);

/**
 * @brief The value of a string argument of a command, empty if it carries none.
 *
 * Only the first occurrence of the argument is considered, which is the command's own: the
 * arguments of the objects nested in it, e.g. the new nodes of a putnodes, are serialized after it.
 */
std::string commandStringArg(const std::string& command, const std::string& argName);

/**
 * @class ScopedHttpReqPostHook
 * @brief Installs an onHttpReqPost hook for as long as it lives.
 *
 * The hook already in place, if any, is offered every request first and stays in charge of the ones
 * it handles, and is put back on destruction.
 *
 * The hook can still be called after this object is destroyed: an SDK thread may have copied it
 * just before and call the copy afterwards. Whatever the hook captures must stay valid for such a
 * call, so capture state by value, for instance through a shared_ptr, rather than by reference to
 * the test's stack.
 */
class ScopedHttpReqPostHook
{
public:
    using Hook = std::function<bool(::mega::HttpReq*)>;

    explicit ScopedHttpReqPostHook(Hook hook);
    ~ScopedHttpReqPostHook();

    ScopedHttpReqPostHook(const ScopedHttpReqPostHook&) = delete;
    ScopedHttpReqPostHook& operator=(const ScopedHttpReqPostHook&) = delete;

private:
    Hook mPrev;
};

/**
 * @class ScopedApiErrorInjector
 * @brief Answers the API requests carrying an accepted command with the given error, locally,
 * instead of letting them be sent.
 *
 * The whole batch is failed command by command, as the API would answer a request whose commands
 * failed individually: an error for the request as a whole would make the client log out.
 */
class ScopedApiErrorInjector
{
public:
    using CommandPredicate = std::function<bool(const std::string& command)>;

    /**
     * @brief The detail the API sends alongside an error that carries one, as "u" and "l".
     *
     * Only an ETD takedown does; MegaError::getUserStatus and MegaError::getLinkStatus expose
     * them. Without it the error is answered as a bare code, which is what most of them are.
     */
    struct ExtraInfo
    {
        int64_t userStatus;
        int64_t linkStatus;
    };

    ScopedApiErrorInjector(::mega::error e, CommandPredicate accept):
        ScopedApiErrorInjector{e, std::nullopt, std::move(accept)}
    {}

    ScopedApiErrorInjector(::mega::error e, ExtraInfo extraInfo, CommandPredicate accept):
        ScopedApiErrorInjector{e, std::optional<ExtraInfo>{extraInfo}, std::move(accept)}
    {}

    // True once a request has been answered with the error.
    bool fired() const
    {
        return mState->fired.load();
    }

private:
    // Shared with the installed hook, which can still run after this object is gone.
    struct State
    {
        const ::mega::error error;
        const std::optional<ExtraInfo> extraInfo;
        const CommandPredicate accept;
        std::atomic<bool> fired{false};
    };

    ScopedApiErrorInjector(::mega::error e,
                           std::optional<ExtraInfo> extraInfo,
                           CommandPredicate accept);

    static bool injectError(State& state, ::mega::HttpReq* req);

    const std::shared_ptr<State> mState;
    ScopedHttpReqPostHook mHook;
};

/**
 * @class ScopedSc50Counter
 * @brief Counts the sc50 user-alert catch-up requests one client posts, for as long as it lives.
 *
 * The hook is global, so the client is told apart by the logging name its MegaApi was given
 * (MegaApi::setLoggingName), which prefixes the log name of every request that client sends.
 */
class ScopedSc50Counter
{
public:
    explicit ScopedSc50Counter(const std::string& loggingName);

    int count() const
    {
        return mCount.load();
    }

private:
    bool record(::mega::HttpReq* req);

    const std::string mLogNamePrefix;
    std::atomic<int> mCount{0};

    // Declared last so the hook, which holds a pointer to this object, is uninstalled before the
    // members it uses are destroyed.
    ScopedHttpReqPostHook mHook;
};

} // namespace sdk_test

#endif // MEGASDK_DEBUG_TEST_HOOKS_ENABLED

#endif // INCLUDE_INTEGRATION_API_REQUEST_HOOK_H_
