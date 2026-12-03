/**
 * (c) 2013 by Mega Limited, Auckland, New Zealand
 *
 * This file is part of the MEGA SDK - Client Access Engine.
 *
 * Applications using the MEGA API must present a valid application key
 * and comply with the the rules set forth in the Terms of Service.
 *
 * The MEGA SDK is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 *
 * @copyright Simplified (2-clause) BSD License.
 *
 * You should have received a copy of the license along with this
 * program.
 */

#pragma once

#include "mega/gfx.h"
#include "mega/gfx/worker/comms.h"
#include "mega/gfx/worker/comms_client.h"
#include "mega/testhooks.h"

#include <chrono>
#include <memory>
#include <string>
#include <vector>

namespace mega {
namespace gfx {

/**
 * @brief The GfxClient class.
 */
class GfxClient
{
public:

    /**
     * @brief GfxClient cotr
     * @param comms. The implementation of GfxCommunications to be used. GfxClient takes the
     * ownership of the provided object.
     *
     */
    GfxClient(std::unique_ptr<IGfxCommunicationsClient> comms);

    bool runHello(const std::string& text);

#ifdef MEGASDK_DEBUG_TEST_HOOKS_ENABLED
    // Asks the worker to abort and waits until it has exited. Returns false if the
    // command couldn't be sent or the worker didn't exit in time.
    bool runAbort();
#endif

    bool runShutDown();

    bool runGfxTask(const std::string& conceptualname,
                    const std::string& localpath,
                    const std::vector<GfxDimension>& dimensions,
                    std::vector<std::string>& images);

    bool runMediaInfoTask(const std::string& localpath, MediaProperties& properties);

    bool runSupportFormats(std::string& formats, std::string& videoformats);

    static GfxClient create(const std::string& endpointName);

private:
    bool isConnectRetryError(CommError error) const;

    // it retries on some errors
    std::unique_ptr<IEndpoint> connectWithRetry(std::chrono::milliseconds backoff, unsigned int maxRetries);

    std::unique_ptr<IEndpoint> connect();

    template<typename ResponseT, typename RequestT>
    std::unique_ptr<ResponseT>
        sendAndReceive(IEndpoint* endpoint,
                       RequestT command,
                       std::chrono::milliseconds sendTimeout = std::chrono::milliseconds{5000},
                       std::chrono::milliseconds receiveTimeout = std::chrono::milliseconds{5000});

    std::unique_ptr<IGfxCommunicationsClient> mComms;
};

} //namespace gfx
} //namespace mega

