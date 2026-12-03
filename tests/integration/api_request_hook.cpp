#include "api_request_hook.h"

#ifdef MEGASDK_DEBUG_TEST_HOOKS_ENABLED

#include "mega.h"

#include <algorithm>
#include <mutex>
#include <utility>

using namespace mega;

namespace sdk_test
{

std::vector<std::string> splitApiCommands(const std::string& payload)
{
    std::vector<std::string> commands;
    int depth = 0;
    size_t start = 0;
    bool inString = false;

    for (size_t i = 0; i < payload.size(); ++i)
    {
        const char c = payload[i];
        if (inString)
        {
            if (c == '\\')
                ++i;
            else if (c == '"')
                inString = false;
        }
        else if (c == '"')
        {
            inString = true;
        }
        else if (c == '{' || c == '[')
        {
            if (++depth == 2)
                start = i + 1;
        }
        else if (c == '}' || c == ']')
        {
            if (depth-- == 2)
                commands.emplace_back(payload, start, i - start);
            else if (depth < 0)
                break;
        }
    }

    return commands;
}

std::string commandStringArg(const std::string& command, const std::string& argName)
{
    const std::string argToken{"\"" + argName + "\":\""};
    const auto tokenPos = command.find(argToken);
    if (tokenPos == std::string::npos)
        return {};

    const auto valueStart = tokenPos + argToken.size();
    const auto valueEnd = command.find('"', valueStart);
    if (valueEnd == std::string::npos)
        return {};

    return command.substr(valueStart, valueEnd - valueStart);
}

ScopedHttpReqPostHook::ScopedHttpReqPostHook(Hook hook)
{
    // The SDK threads read the hook under this lock.
    std::lock_guard<std::mutex> g(globalMegaTestHooks.mMutex);
    mPrev = globalMegaTestHooks.onHttpReqPost;
    globalMegaTestHooks.onHttpReqPost = [prev = mPrev, hook = std::move(hook)](HttpReq* req)
    {
        return (prev && prev(req)) || (hook && hook(req));
    };
}

ScopedHttpReqPostHook::~ScopedHttpReqPostHook()
{
    std::lock_guard<std::mutex> g(globalMegaTestHooks.mMutex);
    globalMegaTestHooks.onHttpReqPost = std::move(mPrev);
}

ScopedApiErrorInjector::ScopedApiErrorInjector(const error e,
                                               std::optional<ExtraInfo> extraInfo,
                                               CommandPredicate accept):
    mState{new State{e, std::move(extraInfo), std::move(accept)}},
    mHook{[state = mState](HttpReq* req)
          {
              return injectError(*state, req);
          }}
{}

bool ScopedApiErrorInjector::injectError(State& state, HttpReq* const req)
{
    if (!req || req->type != REQ_JSON || !req->out)
        return false;

    const auto commands = splitApiCommands(*req->out);
    if (!state.accept || std::none_of(commands.begin(), commands.end(), state.accept))
        return false;

    // An error with extra info is an object; a bare one is just its code. Command::checkError
    // reads both, per command.
    const std::string answer =
        state.extraInfo ? "{\"err\":" + std::to_string(static_cast<int>(state.error)) +
                              ",\"u\":" + std::to_string(state.extraInfo->userStatus) +
                              ",\"l\":" + std::to_string(state.extraInfo->linkStatus) + "}" :
                          std::to_string(static_cast<int>(state.error));

    std::string reply{"["};
    for (size_t i = 0; i < commands.size(); ++i)
    {
        if (i)
            reply += ',';
        reply += answer;
    }
    reply += ']';

    LOG_info << "SIMULATING ERROR " << state.error << " for an API request with " << commands.size()
             << " command(s): " << reply;

    req->in = std::move(reply);
    req->httpstatus = 200;
    req->contentlength = static_cast<m_off_t>(req->in.size());
    req->bufpos = req->contentlength;
    req->status = REQ_SUCCESS;
    state.fired = true;
    return true;
}

ScopedSc50Counter::ScopedSc50Counter(const std::string& loggingName):
    mLogNamePrefix{") " + loggingName + " sc50 "},
    mHook{[this](HttpReq* req)
          {
              return record(req);
          }}
{}

bool ScopedSc50Counter::record(HttpReq* const req)
{
    if (req && req->posturl.find("?c=50") != std::string::npos &&
        // HttpReq prepends "(Req#N) " to every log name
        req->getLogName().find(mLogNamePrefix) != std::string::npos)
    {
        ++mCount;
    }

    return false; // it only watches the request, it never handles it
}

} // namespace sdk_test

#endif // MEGASDK_DEBUG_TEST_HOOKS_ENABLED
