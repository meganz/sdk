/**
 * @file posix/net.cpp
 * @brief POSIX network access layer (using cURL)
 *
 * (c) 2013-2017 by Mega Limited, Auckland, New Zealand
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

#include "mega.h"
#include "mega/hashcash.h"
#include "mega/logging.h"
#include "mega/posix/meganet.h"
#include "mega/testhooks.h"
#include "mega/transfer/ws/ws_restore_policy.h" // ws::wsUrlHash8 (WS builds)
#include "mega/utils.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN // Reduce content pulled in by Windows.h -> speed up compile time
#include <In6addr.h>
#include <Inaddr.h>

#include <ws2tcpip.h>
#else // _WIN32
#include <arpa/inet.h>
#include <netinet/in.h>
#endif // ! _WIN32

#if defined(USE_OPENSSL)
#include <openssl/err.h>
#endif

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <limits>
#include <string_view>

#define MAX_SPEED_CONTROL_TIMEOUT_MS 500

namespace mega {

namespace
{

bool fitsInCurlOffT(size_t value)
{
    return value <= static_cast<size_t>(std::numeric_limits<curl_off_t>::max());
}

} // unnamed namespace

std::atomic<bool> g_netLoggingOn{false};

#define NET_verbose if (g_netLoggingOn) LOG_verbose
#define NET_debug if (g_netLoggingOn) LOG_debug

#if defined(_WIN32)

HANDLE SockInfo::sharedEventHandle()
{
    return mSharedEvent;
}

bool SockInfo::createAssociateEvent()
{
    int events = (mode & SockInfo::READ ? FD_READ : 0) | (mode & SockInfo::WRITE ? FD_WRITE : 0);

    if (associatedHandleEvents != events)
    {
        if (WSAEventSelect(fd, mSharedEvent, events))
        {
            auto err = WSAGetLastError();
            LOG_err << "WSAEventSelect failed " << fd << " " << mSharedEvent << " " << events << " " << err;
            closeEvent();
            return false;
        }
        associatedHandleEvents = events;
    }
    return true;
}

bool SockInfo::checkEvent(bool& read, bool& write, bool logErr)
{
    WSANETWORKEVENTS wne;
    memset(&wne, 0, sizeof(wne));
    auto err = WSAEnumNetworkEvents(fd, NULL, &wne);
    if (err)
    {
        if (logErr)
        {
            auto e = WSAGetLastError();
            LOG_err << "WSAEnumNetworkEvents error " << e;
        }
        return false;
    }

    read = 0 != (FD_READ & wne.lNetworkEvents);
    write = 0 != (FD_WRITE & wne.lNetworkEvents);

    // Even though the writeable network event occurred, double check there is no space available in the write buffer
    // Otherwise curl can report a spurious timeout error

    if (FD_WRITE & associatedHandleEvents)
    {
        // per https://curl.haxx.se/mail/lib-2009-10/0313.html check if the socket has any buffer space

        // The trick is that we want to wait on the event handle to know when we can read and write
        // that works fine for read, however for write the event is not signalled in the normal case
        // where curl wrote to the socket, but not enough to cause it to become unwriteable for now.
        // So, we need to signal curl to write again if it has more data to write, if the socket can take
        // more data.  This trick with WSASend for 0 bytes enables that - if it fails with would-block
        // then we can stop asking curl to write to the socket, and start waiting on the handle to
        // know when to try again.
        // If curl has finished writing to the socket, it will call us back to change the mode to read only.

        WSABUF buf{ 0, (CHAR*)&buf };
        DWORD bSent = 0;
        auto writeResult = WSASend(fd, &buf, 1, &bSent, 0, NULL, NULL);
        auto writeError = WSAGetLastError();
        write = writeResult == 0 || (writeError != WSAEWOULDBLOCK && writeError != WSAENOTCONN);
        if (writeResult != 0 && writeError != WSAEWOULDBLOCK && writeError != WSAENOTCONN)
        {
            LOG_err << "Unexpected WSASend check error: " << writeError;
        }
    }

    if (read || write)
    {
        signalledWrite = signalledWrite || write;
        return true;   // if we return true, both read and write must have been set.
    }
    return false;
}

void SockInfo::closeEvent(bool adjustSocket)
{
    if (adjustSocket)
    {
        int result = WSAEventSelect(fd, NULL, 0); // cancel association by specifying lNetworkEvents = 0
        if (result)
        {
            auto err = WSAGetLastError();
            LOG_err << "WSAEventSelect error: " << err;
        }
    }
    associatedHandleEvents = 0;
    signalledWrite = false;
}

SockInfo::SockInfo(SockInfo&& o)
    : fd(o.fd)
    , mode(o.mode)
    , signalledWrite(o.signalledWrite)
    , mSharedEvent(o.mSharedEvent)
    , associatedHandleEvents(o.associatedHandleEvents)
{
}

SockInfo::~SockInfo()
{
}
#endif

std::mutex CurlHttpIO::curlMutex;

// SDK-6515: guarded by CurlHttpIO::curlMutex, exactly like instanceCount. Set once and never
// cleared - see CurlHttpIO::keepGlobalStateAlive(). A file-static is safe because exactly one
// TU compiles this file per platform (UNIX: src/posix/net.cpp; WIN32: src/win32/net.cpp, which
// only #includes it).
static bool sKeepCurlGlobalState = false;

void CurlHttpIO::keepGlobalStateAlive()
{
    std::lock_guard<std::mutex> g(curlMutex);
    sKeepCurlGlobalState = true;
}

// SDK-5360 (Design A): lock callbacks for the process-wide `curlsh` share handle. One mutex
// per curl_lock_data slot; libcurl passes the slot index, which we bound-check against
// CURL_LOCK_DATA_LAST before indexing. Held only for the microsecond cache touch, never across
// curl_easy_perform, so concurrent WS handshakes are not re-serialized. See meganet.h.
std::mutex CurlHttpIO::sCurlShareMutexes[CURL_LOCK_DATA_LAST];

void CurlHttpIO::curlsh_lock(CURL*, curl_lock_data data, curl_lock_access, void*)
{
    if (data < CURL_LOCK_DATA_LAST)
    {
        sCurlShareMutexes[data].lock();
    }
}

void CurlHttpIO::curlsh_unlock(CURL*, curl_lock_data data, void*)
{
    if (data < CURL_LOCK_DATA_LAST)
    {
        sCurlShareMutexes[data].unlock();
    }
}

#if defined(USE_OPENSSL) && !defined(OPENSSL_IS_BORINGSSL)

std::recursive_mutex **CurlHttpIO::sslMutexes = NULL;
static std::mutex lock_init_mutex;
void CurlHttpIO::locking_function(int mode, int lockNumber, const char *, int)
{
    std::recursive_mutex *mutex = sslMutexes[lockNumber];
    if (mutex == NULL)
    {
        // we still have to be careful about multiple threads getting to this point simultaneously
        lock_init_mutex.lock();
        mutex = sslMutexes[lockNumber];
        if (!mutex)
        {
            mutex = sslMutexes[lockNumber] = new std::recursive_mutex;
        }
        lock_init_mutex.unlock();
    }

    if (mode & CRYPTO_LOCK)
    {
        mutex->lock();
    }
    else
    {
        mutex->unlock();
    }
}

#if OPENSSL_VERSION_NUMBER >= 0x10000000 || defined (LIBRESSL_VERSION_NUMBER)
void CurlHttpIO::id_function([[maybe_unused]] CRYPTO_THREADID* id)
{
    CRYPTO_THREADID_set_pointer(id, (void *)THREAD_CLASS::currentThreadId());
}
#else
unsigned long CurlHttpIO::id_function()
{
    return THREAD_CLASS::currentThreadId();
}
#endif

#endif

CurlHttpIO::CurlHttpIO()
{
#ifdef WIN32
    mSocketsWaitEvent = WSACreateEvent();
    if (mSocketsWaitEvent == WSA_INVALID_EVENT)
    {
        LOG_err << "Failed to create WSA event for cURL";
    }
#endif

    curl_version_info_data* data = curl_version_info(CURLVERSION_NOW);
    if (data->version)
    {
        LOG_debug << "curl version: " << data->version;
    }

    if (data->ssl_version)
    {
        LOG_debug << "SSL version: " << data->ssl_version;

        string curlssl = data->ssl_version;
        tolower_string(curlssl);
        if (strstr(curlssl.c_str(), "gskit"))
        {
            LOG_fatal << "Unsupported SSL backend (GSKit). Aborting.";
            throw std::runtime_error("Unsupported SSL backend (GSKit). Aborting.");
        }

        if (data->version_num < 0x072c00 // At least curl 7.44.0
#ifdef USE_OPENSSL
            && !(strstr(curlssl.c_str(), "openssl") && data->version_num > 0x070b00)
        // or curl 7.11.0 with OpenSSL
#endif
        )
        {
            LOG_fatal << "curl built without public key pinning support. Aborting.";
            throw std::runtime_error("curl built without public key pinning support. Aborting.");
        }
    }

    if (data->libz_version)
    {
        LOG_debug << "libz version: " << data->libz_version;
    }

    if (data->zstd_version)
    {
        LOG_debug << "zstd version: " << data->zstd_version;
    }

    int i;
    for (i = 0; data->protocols[i]; i++)
    {
        if (strstr(data->protocols[i], "http"))
        {
            break;
        }
    }

    if (!data->protocols[i] || !(data->features & CURL_VERSION_SSL))
    {
        LOG_fatal << "curl built without HTTP/HTTPS support. Aborting.";
        throw std::runtime_error("curl built without HTTP/HTTPS support. Aborting.");
    }

#ifdef MEGA_USE_WSUPLOAD
    // A header/runtime ABI mismatch can fail in the dynamic loader before this constructor runs.
    const char* const* protocols = data ? data->protocols : nullptr;
    bool supportsWss = false;
    for (; protocols && *protocols; ++protocols)
    {
        if (std::string_view(*protocols) == "wss")
        {
            supportsWss = true;
            break;
        }
    }

    if (!supportsWss)
    {
        LOG_fatal
            << "libcurl built without WebSocket support required by MEGA_USE_WSUPLOAD. Aborting.";
        throw std::runtime_error(
            "libcurl built without WebSocket support required by MEGA_USE_WSUPLOAD. Aborting.");
    }
#endif

    if (data->ares)
    {
        int version{data->ares_num};
        int major{(version >> 16) & 0xFF};
        int minor{(version >> 8) & 0xFF};
        int patch{version & 0xFF};
        LOG_debug << "curl built with c-ares backend as DNS resolver.";
        LOG_debug << "c-ares version: " << major << "." << minor << "." << patch;
    }

    dnsok = false;
    reset = false;
    statechange = false;
    disconnecting = false;
    maxspeed[GET] = 0;
    maxspeed[PUT] = 0;
    pkpErrors = 0;

    WAIT_CLASS::bumpds();

    curlMutex.lock();

#if defined(USE_OPENSSL) && !defined(OPENSSL_IS_BORINGSSL)

    // It's needed to check if sslMutexes have been already initialized because
    // in OpenSSL versions >= 1.1.0 these mutexes are not needed anymore and
    // CRYPTO_get_locking_callback() always returns NULL.
    // OPENSSL_VERSION_NUMBER could be used to skip this initialization, but
    // since there are so many implementations of OpenSSL, I think that it's
    // safer to provide the mutexes even if they are not really needed.
    if (!CRYPTO_get_locking_callback() && !sslMutexes
#if OPENSSL_VERSION_NUMBER >= 0x10000000  || defined (LIBRESSL_VERSION_NUMBER)
        && !CRYPTO_THREADID_get_callback())
#else
        && !CRYPTO_get_id_callback())
#endif
    {
        LOG_debug << "Initializing OpenSSL locking callbacks";
        size_t numLocks = CRYPTO_num_locks();
        sslMutexes = new std::recursive_mutex*[numLocks];
        memset(sslMutexes, 0, numLocks * sizeof(std::recursive_mutex*));
#if OPENSSL_VERSION_NUMBER >= 0x10000000  || defined (LIBRESSL_VERSION_NUMBER)
        ((void)(CRYPTO_THREADID_set_callback(CurlHttpIO::id_function)));
#else
        CRYPTO_set_id_callback(CurlHttpIO::id_function);
#endif
        CRYPTO_set_locking_callback(CurlHttpIO::locking_function);
    }

#endif

    if (++instanceCount == 1)
    {
        curl_global_init(CURL_GLOBAL_DEFAULT);
    };

    curlMutex.unlock();

    curlm[API] = curl_multi_init();
    curlm[GET] = curl_multi_init();
    curlm[PUT] = curl_multi_init();
    numconnections[API] = 0;
    numconnections[GET] = 0;
    numconnections[PUT] = 0;

    curl_multi_setopt(curlm[API], CURLMOPT_SOCKETFUNCTION, api_socket_callback);
    curl_multi_setopt(curlm[API], CURLMOPT_SOCKETDATA, this);
    curl_multi_setopt(curlm[API], CURLMOPT_TIMERFUNCTION, api_timer_callback);
    curl_multi_setopt(curlm[API], CURLMOPT_TIMERDATA, this);
    curltimeoutreset[API] = -1;
    arerequestspaused[API] = false;

    curl_multi_setopt(curlm[GET], CURLMOPT_SOCKETFUNCTION, download_socket_callback);
    curl_multi_setopt(curlm[GET], CURLMOPT_SOCKETDATA, this);
    curl_multi_setopt(curlm[GET], CURLMOPT_TIMERFUNCTION, download_timer_callback);
    curl_multi_setopt(curlm[GET], CURLMOPT_TIMERDATA, this);
    // Bound both cached connections and connections awaiting TLS shutdown. The
    // latter are outside MAXCONNECTS and can otherwise exhaust file descriptors.
    curl_multi_setopt(curlm[GET], CURLMOPT_MAXCONNECTS, 200L);
    curl_multi_setopt(curlm[GET], CURLMOPT_MAX_TOTAL_CONNECTIONS, 200L);
    curltimeoutreset[GET] = -1;
    arerequestspaused[GET] = false;

    curl_multi_setopt(curlm[PUT], CURLMOPT_SOCKETFUNCTION, upload_socket_callback);
    curl_multi_setopt(curlm[PUT], CURLMOPT_SOCKETDATA, this);
    curl_multi_setopt(curlm[PUT], CURLMOPT_TIMERFUNCTION, upload_timer_callback);
    curl_multi_setopt(curlm[PUT], CURLMOPT_TIMERDATA, this);
    curl_multi_setopt(curlm[PUT], CURLMOPT_MAXCONNECTS, 200L);
    curl_multi_setopt(curlm[PUT], CURLMOPT_MAX_TOTAL_CONNECTIONS, 200L);

    curltimeoutreset[PUT] = -1;
    arerequestspaused[PUT] = false;

    curlsh = curl_share_init();
    curl_share_setopt(curlsh, CURLSHOPT_SHARE, CURL_LOCK_DATA_DNS);
    curl_share_setopt(curlsh, CURLSHOPT_SHARE, CURL_LOCK_DATA_SSL_SESSION);
    // SDK-5360 (Design A): make `curlsh` safe for concurrent users (WS handshakes now run on
    // worker threads). USERDATA not needed: the mutex array is static. See meganet.h.
    curl_share_setopt(curlsh, CURLSHOPT_LOCKFUNC, CurlHttpIO::curlsh_lock);
    curl_share_setopt(curlsh, CURLSHOPT_UNLOCKFUNC, CurlHttpIO::curlsh_unlock);

    contenttypejson = curl_slist_append(NULL, "Content-Type: application/json");
    contenttypejson = curl_slist_append(contenttypejson, "Expect:");

    contenttypebinary = curl_slist_append(NULL, "Content-Type: application/octet-stream");
    contenttypebinary = curl_slist_append(contenttypebinary, "Expect:");

    proxyinflight = 0;
    waiter = NULL;
    proxyport = 0;
    proxytype = Proxy::AUTO;
}

void CurlHttpIO::addcurlevents(Waiter* eventWaiter, direction_t d)
{
#ifdef MEGA_MEASURE_CODE
    CodeCounter::ScopeTimer ccst(countAddCurlEventsCode);
#endif

#if defined(_WIN32)
    bool anyWriters = false;
#endif

    SockInfoMap &socketmap = curlsockets[d];
    for (SockInfoMap::iterator it = socketmap.begin(); it != socketmap.end(); it++)
    {
        SockInfo &info = it->second;
        if (!info.mode)
        {
            continue;
        }

#if defined(_WIN32)
        anyWriters = anyWriters || info.signalledWrite;
        info.signalledWrite = false;
        info.createAssociateEvent();
#else

        if (info.mode & SockInfo::READ)
        {
            static_cast<PosixWaiter*>(eventWaiter)->watchReadable(info.fd);
        }

        if (info.mode & SockInfo::WRITE)
        {
            static_cast<PosixWaiter*>(eventWaiter)->watchWritable(info.fd);
        }
#endif
   }

#if defined(_WIN32)
    if (anyWriters)
    {
        // so long as we are writing at least one socket, keep looping until the socket is full, then start waiting on its associated event
        static_cast<WinWaiter*>(eventWaiter)->maxds = 0;
    }
#endif
}

int CurlHttpIO::checkevents(Waiter*)
{
#ifdef WIN32
    // if this assert triggers, it means that we detected that cURL needs to be called,
    // and it was not called.  Since we reset the event, we don't get another chance.
    assert(!mSocketsWaitEvent_curl_call_needed);
    bool wasSet = WAIT_OBJECT_0 == WaitForSingleObject(mSocketsWaitEvent, 0);
    mSocketsWaitEvent_curl_call_needed = wasSet;
    ResetEvent(mSocketsWaitEvent);
    return wasSet ? Waiter::NEEDEXEC : 0;
#else
    return 0;
#endif
}

void CurlHttpIO::closecurlevents(direction_t d)
{
    SockInfoMap &socketmap = curlsockets[d];
#if defined(_WIN32)
    for (SockInfoMap::iterator it = socketmap.begin(); it != socketmap.end(); it++)
    {
        it->second.closeEvent(false);
    }
#endif
    socketmap.clear();
}

void CurlHttpIO::processcurlevents(direction_t d)
{
#ifdef MEGA_MEASURE_CODE
    CodeCounter::ScopeTimer ccst(countProcessCurlEventsCode);
#endif

#ifdef WIN32
    mSocketsWaitEvent_curl_call_needed = false;
#else
    auto* w = static_cast<PosixWaiter*>(waiter);
#endif

    int dummy = 0;
    SockInfoMap* socketmap = &curlsockets[d];

    // Keep going after a transfer pauses itself for the speed limit. curl stops polling the socket
    // of a paused transfer, so the sockets left here belong to transfers that still run, and to new
    // connections that are resolving, connecting or negotiating TLS, which must not wait for the
    // speed limit.
    for (SockInfoMap::iterator it = socketmap->begin(); it != socketmap->end();)
    {
        SockInfo &info = (it++)->second;
        if (!info.mode)
        {
            continue;
        }

#if defined(_WIN32)
        bool read, write;
        if (info.checkEvent(read, write)) // if checkEvent returns true, both `read` and `write` have been set.
        {
            //LOG_verbose << "Calling curl for socket " << info.fd << (read && write ? " both" : (read ? " read" : " write"));
            curl_multi_socket_action(curlm[d], info.fd,
                                     (read ? CURL_CSELECT_IN : 0)
                                   | (write ? CURL_CSELECT_OUT : 0), &dummy);
        }
#else
        const bool readable = (info.mode & SockInfo::READ) && w->isReadable(info.fd);
        const bool writable = (info.mode & SockInfo::WRITE) && w->isWritable(info.fd);

        if (readable || writable)
        {
            curl_multi_socket_action(curlm[d],
                                     info.fd,
                                     (readable ? CURL_CSELECT_IN : 0) |
                                         (writable ? CURL_CSELECT_OUT : 0),
                                     &dummy);
        }
#endif
    }

    if (curltimeoutreset[d] >= 0 && curltimeoutreset[d] <= Waiter::ds)
    {
        curltimeoutreset[d] = -1;
        NET_debug << "Informing cURL of timeout reached for " << d << " at " << Waiter::ds;
        curl_multi_socket_action(curlm[d], CURL_SOCKET_TIMEOUT, 0, &dummy);
    }

    for (SockInfoMap::iterator it = socketmap->begin(); it != socketmap->end();)
    {
        SockInfo &info = it->second;
        if (!info.mode)
        {
            socketmap->erase(it++);
        }
        else
        {
            it++;
        }
    }
}

CurlHttpIO::~CurlHttpIO()
{
    disconnecting = true;
    curl_multi_cleanup(curlm[API]);
    curl_multi_cleanup(curlm[GET]);
    curl_multi_cleanup(curlm[PUT]);
    // SDK-6515: CURLSHE_IN_USE means an easy handle still has CURLOPT_SHARE attached (an
    // in-flight WS handshake, or a request handle that outlived the multi cleanup above) and
    // libcurl has left the share allocated; any other non-OK code is a bad share handle. Log it
    // instead of losing the only trace of that.
    if (const CURLSHcode shareRc = curl_share_cleanup(curlsh); shareRc != CURLSHE_OK)
    {
        LOG_warn << "CurlHttpIO: curl_share_cleanup() returned " << shareRc << " ("
                 << curl_share_strerror(shareRc) << "): the share handle was not freed";
    }

    closecurlevents(API);
    closecurlevents(GET);
    closecurlevents(PUT);

#ifdef WIN32
    WSACloseEvent(mSocketsWaitEvent);
#endif

    curlMutex.lock();
    const int remainingInstances = --instanceCount;
    const bool globalCleanupPerformed = (remainingInstances == 0) && !sKeepCurlGlobalState;
    if (globalCleanupPerformed)
    {
        curl_global_cleanup();
    }
    curlMutex.unlock();

    if (remainingInstances == 0 && !globalCleanupPerformed)
    {
        LOG_warn << "CurlHttpIO: last instance destroyed but curl_global_cleanup() skipped: a "
                    "WS upload engine was leaked at locallogout and its orphaned worker may "
                    "still call into libcurl (SDK-6515)";
    }
    DEBUG_TEST_HOOK_CURL_GLOBAL_CLEANUP(remainingInstances, globalCleanupPerformed);

    curl_slist_free_all(contenttypejson);
    curl_slist_free_all(contenttypebinary);
}

int CurlHttpIO::instanceCount = 0;

void CurlHttpIO::setuseragent(string* u)
{
    std::lock_guard<std::mutex> g(mNetConfigMutex);
    useragent = *u;
}

bool CurlHttpIO::setdnsservers(const char* servers)
{
    const curl_version_info_data* data = curl_version_info(CURLVERSION_NOW);

    if (!data->ares)
    {
        return false;
    }

    if (servers)
    {
        {
            std::lock_guard<std::mutex> g(mNetConfigMutex);
            dnsservers = servers;
        }
        LOG_debug << "Setting custom DNS servers: " << servers;
    }
    return true;
}

void CurlHttpIO::disconnect()
{
    LOG_debug << "Reinitializing the network layer";
    disconnecting = true;
    assert(!numconnections[API] && !numconnections[GET] && !numconnections[PUT]);

    curl_multi_cleanup(curlm[API]);
    curl_multi_cleanup(curlm[GET]);
    curl_multi_cleanup(curlm[PUT]);

    if (numconnections[API] || numconnections[GET] || numconnections[PUT])
    {
        LOG_err << "Disconnecting without cancelling all requests first";
        numconnections[API] = 0;
        numconnections[GET] = 0;
        numconnections[PUT] = 0;
    }

    closecurlevents(API);
    closecurlevents(GET);
    closecurlevents(PUT);

    curlm[API] = curl_multi_init();
    curlm[GET] = curl_multi_init();
    curlm[PUT] = curl_multi_init();
    curl_multi_setopt(curlm[API], CURLMOPT_SOCKETFUNCTION, api_socket_callback);
    curl_multi_setopt(curlm[API], CURLMOPT_SOCKETDATA, this);
    curl_multi_setopt(curlm[API], CURLMOPT_TIMERFUNCTION, api_timer_callback);
    curl_multi_setopt(curlm[API], CURLMOPT_TIMERDATA, this);
    curltimeoutreset[API] = -1;
    arerequestspaused[API] = false;

    curl_multi_setopt(curlm[GET], CURLMOPT_SOCKETFUNCTION, download_socket_callback);
    curl_multi_setopt(curlm[GET], CURLMOPT_SOCKETDATA, this);
    curl_multi_setopt(curlm[GET], CURLMOPT_TIMERFUNCTION, download_timer_callback);
    curl_multi_setopt(curlm[GET], CURLMOPT_TIMERDATA, this);
    // Reapply both limits when recreating the multi handles.
    curl_multi_setopt(curlm[GET], CURLMOPT_MAXCONNECTS, 200L);
    curl_multi_setopt(curlm[GET], CURLMOPT_MAX_TOTAL_CONNECTIONS, 200L);
    curltimeoutreset[GET] = -1;
    arerequestspaused[GET] = false;


    curl_multi_setopt(curlm[PUT], CURLMOPT_SOCKETFUNCTION, upload_socket_callback);
    curl_multi_setopt(curlm[PUT], CURLMOPT_SOCKETDATA, this);
    curl_multi_setopt(curlm[PUT], CURLMOPT_TIMERFUNCTION, upload_timer_callback);
    curl_multi_setopt(curlm[PUT], CURLMOPT_TIMERDATA, this);
    curl_multi_setopt(curlm[PUT], CURLMOPT_MAXCONNECTS, 200L);
    curl_multi_setopt(curlm[PUT], CURLMOPT_MAX_TOTAL_CONNECTIONS, 200L);
    curltimeoutreset[PUT] = -1;
    arerequestspaused[PUT] = false;

    disconnecting = false;
    bool proxyResolved = false;
    {
        std::lock_guard<std::mutex> g(mNetConfigMutex);
        if (proxyurl.size() && !proxyip.size())
        {
            request_proxy_ip_locked();
            proxyResolved = true;
        }
    }
    if (proxyResolved)
    {
        LOG_debug << "Unresolved proxy name. Resolving...";
    }
}

bool CurlHttpIO::setmaxdownloadspeed(m_off_t bpslimit)
{
    LOG_debug << "[CurlHttpIO::setmaxdownloadspeed] Set max download speed to " << bpslimit
              << " B/s";
    maxspeed[GET] = bpslimit;
    return true;
}

bool CurlHttpIO::setmaxuploadspeed(m_off_t bpslimit)
{
    LOG_debug << "[CurlHttpIO::setmaxuploadspeed] Set max upload speed to " << bpslimit << " B/s";
    maxspeed[PUT] = bpslimit;
    return true;
}

m_off_t CurlHttpIO::getmaxdownloadspeed()
{
    return maxspeed[GET];
}

m_off_t CurlHttpIO::getmaxuploadspeed()
{
    return maxspeed[PUT];
}

int CurlHttpIO::cacheresolvedurls(const std::vector<string>& urls, const std::vector<string>& ips)
{
    // Each URI should be associated with an IPv4 and an IPv6 address.
    if (ips.size() != urls.size() * 2)
        return -1;

    // Assume all IPs are valid.
    auto result = 0;

    // Add URLs with a valid IPv4 address to the cache.
    for (auto i = 0u; i < urls.size(); ++i)
    {
        // Get a copy of this URI's IPv4 and IPv6 addresses.
        auto ipv4 = ips[i * 2];
        auto ipv6 = ips[i * 2 + 1];

        // URI doesn't have a valid IPv4 address.
        if (!isValidIPv4Address(ipv4))
        {
            ipv4.clear();
            ++result;
        }

        // URI doesn't have a valid IPv6 address.
        if (!isValidIPv6Address(ipv6))
        {
            ipv6.clear();
            ++result;
        }

        std::string host;
        std::string scheme;
        int port;

        // Couldn't extract the URI's host name.
        if (!crackURI(urls[i], scheme, host, port) || host.empty())
            continue;

        // URI isn't in the cache and has no valid IP addresses.
        if (ipv4.empty() && ipv6.empty() && !dnscache.count(host))
            continue;

        // Add a DNS cache entry for this host.
        auto& entry = dnscache[host];

        // Update the host's IP addresses.
        entry.ipv4 = std::move(ipv4);
        entry.ipv6 = std::move(ipv6);
    }

    // Let our caller know the cache was updated.
    return result;
}

// wake up from cURL I/O
void CurlHttpIO::addevents(Waiter* w, int)
{
#ifdef MEGA_MEASURE_CODE
    CodeCounter::ScopeTimer ccst(countCurlHttpIOAddevents);
#endif

    waiter = (WAIT_CLASS*)w;
    long curltimeoutms = -1;

    addcurlevents(waiter, API);

#ifdef WIN32
    ((WinWaiter*)waiter)->addhandle(mSocketsWaitEvent, Waiter::NEEDEXEC);
#endif

    if (curltimeoutreset[API] >= 0)
    {
        m_time_t ds = curltimeoutreset[API] - Waiter::ds;
        if (ds <= 0)
        {
            curltimeoutms = 0;
        }
        else
        {
            if (curltimeoutms < 0 || curltimeoutms > ds * 100)
            {
                curltimeoutms = long(ds * 100);
            }
        }
    }

    for (int d = GET; d == GET || d == PUT; d += PUT - GET)
    {
        // Paused transfers are resumed by doio(), so wake up soon enough to do it.
        if (arerequestspaused[d])
        {
            if (curltimeoutms < 0 || curltimeoutms > 100)
            {
                curltimeoutms = 100;
            }
        }

        addcurlevents(waiter, (direction_t)d);
        if (curltimeoutreset[d] >= 0)
        {
            m_time_t ds = curltimeoutreset[d] - Waiter::ds;
            if (ds <= 0)
            {
                curltimeoutms = 0;
            }
            else
            {
                if (curltimeoutms < 0 || curltimeoutms > ds * 100)
                {
                    curltimeoutms = long(ds * 100);
                }
            }
        }
    }

    if ((curltimeoutms < 0 || curltimeoutms > MAX_SPEED_CONTROL_TIMEOUT_MS) &&
        (downloadSpeed || uploadSpeed))
    {
        curltimeoutms = MAX_SPEED_CONTROL_TIMEOUT_MS;
    }

    if (curltimeoutms >= 0)
    {
        m_time_t timeoutds = curltimeoutms / 100;
        if (curltimeoutms % 100)
        {
            timeoutds++;
        }

        if (timeoutds < waiter->maxds)
        {
            waiter->maxds = dstime(timeoutds);
        }
    }
}

struct curl_slist* CurlHttpIO::clone_curl_slist(struct curl_slist* inlist)
{
    struct curl_slist* outlist = NULL;
    struct curl_slist* tmp;

    while (inlist)
    {
        tmp = curl_slist_append(outlist, inlist->data);

        if (!tmp)
        {
            curl_slist_free_all(outlist);
            return NULL;
        }

        outlist = tmp;
        inlist = inlist->next;
    }

    return outlist;
}

const char* CurlHttpIO::pubkeyForUrl(const char* url) const
{
    if (Utils::startswith(url, APIURL.c_str()) ||
        Utils::startswith(url, MegaClient::REQSTATURL.c_str()))
    {
        return "sha256//0W38e765pAfPqS3DqSVOrPsC4MEOvRBaXQ7nY1AJ47E=;" // API 1
               "sha256//gSRHRu1asldal0HP95oXM/5RzBfP1OIrPjYsta8og80="; // API 2
    }
    else if (Utils::startswith(url, MegaClient::SFUSTATSURL.c_str()))
    {
        return "sha256//2ZAltznnzY3Iee3NIZPOgqIQVNXVjvDEjWTmAreYVFU=;" // STATSSFU  1
               "sha256//7jLrvaEtfqTCHew0iibvEm2k61iatru+rwhFD7g3nxA="; // STATSSFU  2
    }
    return nullptr;
}
void CurlHttpIO::send_request(CurlHttpContext* httpctx)
{
    CurlHttpIO* httpio = httpctx->httpio;
    HttpReq* req = httpctx->req;
    const auto len = httpctx->len;
    const char* data = httpctx->data;
    const auto requestSize = data ? len : req->out->size();

    LOG_debug << httpctx->req->getLogName() << req->getMethodString()
              << " target URL: " << getSafeUrl(req->posturl);

    if (req->binary)
    {
        LOG_debug << httpctx->req->getLogName() << "[sending " << requestSize
                  << " bytes of raw data]";
    }
    else
    {
        JSON_SENDING << httpctx->req->getLogName() << "Sending " << req->out->size() << ": "
                     << MaxDirectMessage(req->out->c_str(),
                                         req->out->size(),
                                         SimpleLogger::getMaxPayloadLogSize())
                     << " (at ds: " << Waiter::ds << ")";
    }

    req->outpos = 0;

    httpctx->headers = clone_curl_slist(req->type == REQ_JSON ? httpio->contenttypejson : httpio->contenttypebinary);
    httpctx->posturl = req->posturl;

    if (!req->mHashcashToken.empty())
    {
        const auto nextValue =
            gencash(req->mHashcashToken, req->mHashcashEasiness, req->mCancelSnapshot);
        string xHashcashHeader{"X-Hashcash: 1:" + req->mHashcashToken + ":" + std::move(nextValue)};
        httpctx->headers = curl_slist_append(httpctx->headers, xHashcashHeader.c_str());
        LOG_warn << httpctx->req->getLogName() << "X-Hashcash computed: " << xHashcashHeader;
        req->mHashcashToken.clear();
    }

    CURL* curl;
    curl = curl_easy_init();
    if (curl)
    {
        switch (req->method)
        {
        case METHOD_POST:
            if (!fitsInCurlOffT(requestSize))
            {
                LOG_err << req->getLogName()
                        << "Request payload size cannot be represented by curl_off_t: "
                        << requestSize;
                req->status = REQ_FAILURE;
                req->httpiohandle = NULL;
                curl_easy_cleanup(curl);
                curl_slist_free_all(httpctx->headers);
                httpctx->req = NULL;
                delete httpctx;
                httpio->statechange = true;
                return;
            }

            curl_easy_setopt(curl, CURLOPT_POST, 1L);
            curl_easy_setopt(curl,
                             CURLOPT_POSTFIELDSIZE_LARGE,
                             static_cast<curl_off_t>(requestSize));
            break;
        case METHOD_GET:
            curl_easy_setopt(curl, CURLOPT_HTTPGET, 1L);
            break;
        case METHOD_NONE:
            curl_easy_setopt(curl, CURLOPT_NOBODY, 1L);
            break;
        }

        if (req->timeoutms)
        {
            curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, req->timeoutms);
        }

        curl_easy_setopt(curl, CURLOPT_URL, httpctx->posturl.c_str());
        curl_easy_setopt(curl, CURLOPT_READFUNCTION, read_data);
        curl_easy_setopt(curl, CURLOPT_READDATA, (void*)req);
        curl_easy_setopt(curl, CURLOPT_SEEKFUNCTION, seek_data);
        curl_easy_setopt(curl, CURLOPT_SEEKDATA, (void*)req);
        curl_easy_setopt(curl, CURLOPT_USERAGENT, httpio->useragent.c_str());
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, httpctx->headers);
        curl_easy_setopt(curl, CURLOPT_ENCODING, "");
        curl_easy_setopt(curl, CURLOPT_SHARE, httpio->curlsh);
        // Bound the shared DNS cache, including libcurl's negative entries (see meganet.h).
        curl_easy_setopt(curl, CURLOPT_DNS_CACHE_TIMEOUT, CurlHttpIO::kDnsCacheTimeoutSecs);
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_data);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, (void*)req);
        curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, check_header);
        curl_easy_setopt(curl, CURLOPT_HEADERDATA, (void*)req);
        curl_easy_setopt(curl, CURLOPT_PRIVATE, (void*)req);
        // Require TLS 1.2 as a minimum, but leave the maximum unset so TLS 1.3 can be
        // negotiated: on hardened Windows systems the Schannel cipher suite policy may
        // only allow TLS 1.3 suites. Note we previously capped at TLS 1.2 since 2021,
        // because some networks (eg Vodafone UK) dropped TLS 1.3 ClientHello.
        curl_easy_setopt(curl, CURLOPT_SSLVERSION, CURL_SSLVERSION_TLSv1_2);
        curl_easy_setopt(curl, CURLOPT_NOSIGNAL, true);
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, HttpIO::CONNECTTIMEOUT / 10);
        curl_easy_setopt(curl, CURLOPT_TCP_KEEPALIVE, 1L);
        curl_easy_setopt(curl, CURLOPT_TCP_KEEPIDLE,  90L);
        curl_easy_setopt(curl, CURLOPT_TCP_KEEPINTVL, 60L);
        curl_easy_setopt(curl, CURLOPT_SOCKOPTFUNCTION, sockopt_callback);
        curl_easy_setopt(curl, CURLOPT_SOCKOPTDATA, (void*)req);
        curl_easy_setopt(curl, CURLOPT_FAILONERROR, 1L);
        curl_easy_setopt(curl, CURLOPT_QUICK_EXIT, 1L);

        if (httpio->maxspeed[GET] && httpio->maxspeed[GET] <= 102400)
        {
            LOG_debug << "Low maxspeed, set curl buffer size to 4 KB";
            curl_easy_setopt(curl, CURLOPT_BUFFERSIZE, 4096L);
        }

        if (req->minspeed)
        {
            LOG_debug << "Setting low speed limit (<30 Bytes/s) and how much time the speed is allowed to be lower than the limit before aborting (30 secs)";
            curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 60L);
            curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 30L);
        }

        if (!httpio->disablepkp && req->protect)
        {
        #if LIBCURL_VERSION_NUM >= 0x072c00 // At least cURL 7.44.0
            if (curl_easy_setopt(curl,
                                 CURLOPT_PINNEDPUBLICKEY,
                                 httpio->pubkeyForUrl(req->posturl)) == CURLE_OK)
            {
                curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0);
                if (httpio->pkpErrors)
                {
                    curl_easy_setopt(curl, CURLOPT_CERTINFO, 1L);
                }
            }
            else
        #endif
            {
            #ifdef USE_OPENSSL // options only available for OpenSSL
                if (curl_easy_setopt(curl, CURLOPT_SSL_CTX_FUNCTION, ssl_ctx_function) != CURLE_OK)
                {
                    LOG_err << "Could not set curl option CURLOPT_SSL_CTX_FUNCTION";
                }
                if (curl_easy_setopt(curl, CURLOPT_SSL_CTX_DATA, (void*)req) != CURLE_OK)
                {
                    LOG_err << "Could not set curl option CURLOPT_SSL_CTX_DATA";
                }
            #else
                LOG_fatal << "cURL built without support for public key pinning. Aborting.";
                throw std::runtime_error("ccURL built without support for public key pinning. Aborting.");
            #endif

                if (curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1) != CURLE_OK)
                {
                    LOG_err << "Could not set curl option CURLOPT_SSL_VERIFYPEER";
                }
            }
        }
        else
        {
            curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0);
            if (httpio->disablepkp)
            {
                LOG_warn << "Public key pinning disabled.";
            }
        }

        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0);
        curl_easy_setopt(curl, CURLOPT_CAINFO, NULL);
        curl_easy_setopt(curl, CURLOPT_CAPATH, NULL);

        curl_easy_setopt(curl, CURLOPT_DEBUGFUNCTION, debug_callback);
        curl_easy_setopt(curl, CURLOPT_DEBUGDATA, (void*)req);
        curl_easy_setopt(curl, CURLOPT_VERBOSE, 1);

        // An HTTPS request through any HTTP proxy is tunnelled with CONNECT; the proxy's own
        // CONNECT response(s) ("HTTP/1.1 200 Connection established", preceded by a "407"
        // round-trip under proxy auth) would otherwise reach check_header, where the ">= 200"
        // status line sets HttpReq::mResponseStarted before the real request is even sent -
        // permanently disabling the pre-response heartbeat timeout for proxied requests. Suppress
        // the CONNECT headers so only the actual server response drives mResponseStarted. Set
        // unconditionally: it is a no-op when no CONNECT happens (direct, SOCKS, or no proxy) and
        // so also covers Proxy::AUTO / environment (http_proxy) proxies that curl tunnels through.
        // cURL still performs the tunnel/auth handshake internally.
#if LIBCURL_VERSION_NUM >= 0x073600 // CURLOPT_SUPPRESS_CONNECT_HEADERS: curl >= 7.54.0
        curl_easy_setopt(curl, CURLOPT_SUPPRESS_CONNECT_HEADERS, 1L);
#endif

        if (httpio->proxyip.size())
        {
            if (!httpio->proxyschema.size() || !httpio->proxyschema.compare(0, 4, "http"))
            {
                LOG_debug << "Using HTTP proxy";
                curl_easy_setopt(curl, CURLOPT_PROXYTYPE, CURLPROXY_HTTP);
            }
            else if (!httpio->proxyschema.compare(0, 5, "socks"))
            {
                LOG_debug << "Using SOCKS proxy";
                curl_easy_setopt(curl, CURLOPT_PROXYTYPE, CURLPROXY_SOCKS5_HOSTNAME);
            }
            else
            {
                LOG_warn << "Unknown proxy type";
            }

            curl_easy_setopt(curl, CURLOPT_PROXY, httpio->proxyip.c_str());
            curl_easy_setopt(curl, CURLOPT_PROXYAUTH, CURLAUTH_ANY);

            if (httpio->proxyusername.size())
            {
                LOG_debug << "Using proxy authentication " << httpio->proxyusername.size() << " " << httpio->proxypassword.size();
                curl_easy_setopt(curl, CURLOPT_PROXYUSERNAME, httpio->proxyusername.c_str());
                curl_easy_setopt(curl, CURLOPT_PROXYPASSWORD, httpio->proxypassword.c_str());
            }
            else
            {
                LOG_debug << "NOT using proxy authentication";
            }

            if(httpctx->port == 443)
            {
                curl_easy_setopt(curl, CURLOPT_HTTPPROXYTUNNEL, 1L);
            }
        }
        else if (httpio->proxytype == Proxy::NONE)
        {
            curl_easy_setopt(curl, CURLOPT_PROXY, "");
        }
        else if (httpio->proxytype == Proxy::AUTO)
        {
            curl_easy_setopt(curl, CURLOPT_PROXY, nullptr);
        }

        if (!httpio->dnsservers.empty())
        {
            curl_easy_setopt(curl, CURLOPT_DNS_SERVERS, httpio->dnsservers.c_str());
        }

        if (!httpio->proxyip.size())
        {
            auto it = httpio->dnscache.find(httpctx->hostname);

            if (it != httpio->dnscache.end())
            {
                std::ostringstream ostream;

                if (!it->second.ipv4.empty())
                    ostream << it->second.ipv4;

                if (!it->second.ipv6.empty())
                {
                    if (ostream.tellp() > 0)
                        ostream << ",";

                    ostream << "[" << it->second.ipv6 << "]";
                }

                httpio->addDnsResolution(curl,
                                         httpctx->mCurlDnsList,
                                         httpctx->hostname,
                                         ostream.str(),
                                         httpctx->port);
            }
        }

        httpio->numconnections[httpctx->d]++;
        curl_multi_add_handle(httpio->curlm[httpctx->d], curl);
        httpctx->curl = curl;
    }
    else
    {
        req->status = REQ_FAILURE;
        req->httpiohandle = NULL;
        curl_slist_free_all(httpctx->headers);

        httpctx->req = NULL;
        delete httpctx;
    }

    httpio->statechange = true;
}

void CurlHttpIO::request_proxy_ip_locked()
{
    if (!proxyhost.empty() && proxyport)
    {
        // No need to resolve the proxy's IP: cURL will resolve it for us.
        std::ostringstream ostream;
        ostream << proxyhost << ":" << proxyport;
        proxyip = ostream.str();
    }
}

int CurlHttpIO::debug_callback(CURL*, curl_infotype type, char* data, size_t size, void* debugdata)
{
    std::string_view dataView(data, size);
    while (!dataView.empty() && (dataView.back() == '\r' || dataView.back() == '\n')) // Trim
    {
        dataView.remove_suffix(1);
    }

    if (dataView.empty())
    {
        return 0;
    }

    if (type == CURLINFO_TEXT)
    {
        std::string errnoInfo;
        if (dataView.find("SSL_ERROR_SYSCALL") != std::string_view::npos)
        {
            // This function is called quite early by curl code, and hopefully no other call would have
            // modified errno in the meantime.
            errnoInfo = " (System errno: " + std::to_string(errno) +
#if defined(USE_OPENSSL)
                        "; OpenSSL last err: " + std::to_string(ERR_peek_last_error()) +
#endif
                        ")";
        }
        NET_verbose << (debugdata ? static_cast<HttpReq*>(debugdata)->getLogName() : string())
                    << "cURL: " << dataView << errnoInfo;
    }
    else if (type == CURLINFO_HEADER_IN)
    {
        NET_verbose << "CURL incoming header: " << dataView;
    }
    else if (type == CURLINFO_HEADER_OUT)
    {
        NET_verbose << "CURL outgoing header: " << dataView;
    }
    return 0;
}

// POST request to URL
void CurlHttpIO::post(HttpReq* req, const char* data, size_t len)
{
    CurlHttpContext* httpctx = new CurlHttpContext;
    httpctx->curl = NULL;
    httpctx->httpio = this;
    httpctx->req = req;
    httpctx->len = len;
    httpctx->data = data;
    httpctx->headers = NULL;
    httpctx->d = (req->type == REQ_JSON || req->method == METHOD_NONE) ? API : ((data ? len : req->out->size()) ? PUT : GET);
    req->httpiohandle = (void*)httpctx;

    bool validrequest = true;
    if ((proxyurl.size() && !proxyhost.size()) // malformed proxy string
        || (validrequest =
                crackURI(req->posturl, httpctx->schema, httpctx->hostname, httpctx->port)) !=
               true) // invalid request
    {
        if (validrequest)
        {
            LOG_err << "Malformed proxy string: " << proxyurl;
        }
        else
        {
            LOG_err << "Invalid request: " << req->posturl;
        }

        delete httpctx;
        req->httpiohandle = NULL;
        req->status = REQ_FAILURE;
        statechange = true;
        return;
    }

    req->in.clear();
    req->status = REQ_INFLIGHT;
    req->postStartTime = std::chrono::steady_clock::now();

    if (proxyip.size() && req->method != METHOD_NONE)
    {
        // we are using a proxy, don't resolve the IP
        LOG_debug << "Sending the request through the proxy";
        send_request(httpctx);
        return;
    }

    if (proxyurl.size() && proxyinflight)
    {
        // we are waiting for a proxy, queue the request
        pendingrequests.push(httpctx);
        LOG_debug << "Queueing request for the proxy";
        return;
    }

    httpctx->hostheader = "Host: ";
    httpctx->hostheader.append(httpctx->hostname);

    send_request(httpctx);
}

std::optional<Proxy> CurlHttpIO::getproxy() const
{
    std::lock_guard<std::mutex> g(mNetConfigMutex);

    // No prior proxy configuration.
    if (proxytype == Proxy::NONE)
        return std::nullopt;

    Proxy proxy;

    // Copy proxy configuration.
    proxy.setCredentials(proxyusername, proxypassword);
    proxy.setProxyURL(proxyurl);
    proxy.setProxyType(proxytype);

    // Return (possibly invalid) proxy configuration.
    return proxy;
}

void CurlHttpIO::setproxy(const Proxy& proxy)
{
    // Publish the change as ONE coherent generation (SDK-6476): a concurrent WS handshake
    // snapshot must never see the cleared proxyip next to the previous or half-written
    // credentials/type, which would route that handshake around the user's proxy. The lock is
    // released before any log line or request dispatch.
    std::unique_lock<std::mutex> configLock(mNetConfigMutex);

    // clear the previous proxy IP
    proxyip.clear();

    if (proxy.getProxyType() != Proxy::CUSTOM || !proxy.getProxyURL().size())
    {
        proxyschema.clear();
        proxyhost.clear();
        proxyport = 0;
        proxyusername.clear();
        proxypassword.clear();
        proxytype = proxy.getProxyType() == Proxy::AUTO ? Proxy::AUTO : Proxy::NONE;
        proxyurl.clear();
        configLock.unlock();

        LOG_debug << "CurlHttpIO::setproxy:"
                  << (proxy.getProxyType() == Proxy::CUSTOM ? " Invalid arguments." : "")
                  << " type: " << proxy.getProxyType() << " url: " << proxy.getProxyURL()
                  << " Invalidating inflight proxy changes";

        // send pending requests without a proxy
        send_pending_requests();
        return;
    }

    proxyurl = proxy.getProxyURL();
    proxyusername = proxy.getUsername();
    proxypassword = proxy.getPassword();
    proxytype = proxy.getProxyType();

    const bool wellFormed = crackURI(proxyurl, proxyschema, proxyhost, proxyport);
    if (wellFormed)
    {
        request_proxy_ip_locked();
    }
    else
    {
        // mark the proxy as invalid (proxyurl set but proxyhost not set)
        proxyhost.clear();
        proxyschema.clear();
    }
    configLock.unlock();

    LOG_debug << "Setting proxy: " << proxy.getProxyURL();
    if (!wellFormed)
    {
        LOG_err << "Malformed proxy string: " << proxy.getProxyURL();

        // invalidate inflight proxy changes: drop all pending requests
        drop_pending_requests();
    }
}

CurlHttpIO::NetConfigSnapshot CurlHttpIO::netConfigSnapshot() const
{
    std::lock_guard<std::mutex> g(mNetConfigMutex);
    NetConfigSnapshot cfg;
    cfg.useragent = useragent;
    cfg.dnsservers = dnsservers;
    cfg.proxyip = proxyip;
    cfg.proxyschema = proxyschema;
    cfg.proxyusername = proxyusername;
    cfg.proxypassword = proxypassword;
    cfg.proxytype = proxytype;
    return cfg;
}

// cancel pending HTTP request
void CurlHttpIO::cancel(HttpReq* req)
{
    if (req->httpiohandle)
    {
        CurlHttpContext* httpctx = (CurlHttpContext*)req->httpiohandle;
        if (httpctx->curl)
        {
            numconnections[httpctx->d]--;
            pausedrequests[httpctx->d].erase(httpctx->curl);
            curl_multi_remove_handle(curlm[httpctx->d], httpctx->curl);
            curl_easy_cleanup(httpctx->curl);
            curl_slist_free_all(httpctx->headers);
        }

        httpctx->req = NULL;

        if (req->status == REQ_FAILURE || httpctx->curl)
        {
            delete httpctx;
        }

        req->httpstatus = 0;
        req->mErrCode = 0;

        if (req->status != REQ_FAILURE)
        {
            req->status = REQ_FAILURE;
            statechange = true;
        }

        req->httpiohandle = NULL;
    }
}

// real-time progress information on POST data
m_off_t CurlHttpIO::postpos(void* handle)
{
    assert(handle);
    const CurlHttpContext* httpctx = static_cast<CurlHttpContext*>(handle);
    if (!httpctx || !httpctx->curl)
        return 0;

    curl_off_t bytes;
    if (const CURLcode errorCode = curl_easy_getinfo(httpctx->curl, CURLINFO_SIZE_UPLOAD_T, &bytes);
        errorCode)
    {
        LOG_err << "Unable to get CURLINFO_SIZE_UPLOAD_T. Error code: " << errorCode;
        return 0;
    }
    return bytes;
}

// process events
bool CurlHttpIO::doio()
{
    bool result;
    statechange = false;

    result = statechange;
    statechange = false;

    processcurlevents(API);
    result |= multidoio(curlm[API]);

    for (int d = GET; d == GET || d == PUT; d += PUT - GET)
    {
        partialdata[d] = 0;
        if (arerequestspaused[d])
        {
            arerequestspaused[d] = false;
            set<CURL *>::iterator it = pausedrequests[d].begin();
            while (!arerequestspaused[d] && it != pausedrequests[d].end())
            {
                CURL *easy_handle = *it;
                pausedrequests[d].erase(it++);
                curl_easy_pause(easy_handle, CURLPAUSE_CONT);
            }

            if (!arerequestspaused[d])
            {
                int dummy;
                curl_multi_socket_action(curlm[d], CURL_SOCKET_TIMEOUT, 0, &dummy);
            }
        }

        // Also while some transfers stay paused, see processcurlevents().
        processcurlevents((direction_t)d);
        result |= multidoio(curlm[d]);
    }

    return result;
}

bool CurlHttpIO::multidoio(CURLM *curlmhandle)
{
    int dummy = 0;
    CURLMsg* msg;
    bool result;

    while ((msg = curl_multi_info_read(curlmhandle, &dummy)) != nullptr)
    {
        HttpReq* req = NULL;
        if (curl_easy_getinfo(msg->easy_handle, CURLINFO_PRIVATE, (char**)&req) == CURLE_OK && req)
        {
            req->httpio = NULL;

            if (msg->msg == CURLMSG_DONE)
            {
                measureLatency(msg->easy_handle, req);

                CURLcode errorCode = msg->data.result;
                req->mErrCode = errorCode;
                if (errorCode != CURLE_OK && errorCode != CURLE_HTTP_RETURNED_ERROR && errorCode != CURLE_WRITE_ERROR)
                {
                    LOG_debug << req->getLogName() << "CURLMSG_DONE with error " << errorCode
                              << ": " << curl_easy_strerror(errorCode);

#if LIBCURL_VERSION_NUM >= 0x072c00 // At least cURL 7.44.0
                    if (errorCode == CURLE_SSL_PINNEDPUBKEYNOTMATCH)
                    {
                        pkpErrors++;
                        LOG_warn << req->getLogName() << "Invalid public key?";

                        if (pkpErrors == 3)
                        {
                            pkpErrors = 0;

                            LOG_err << req->getLogName()
                                    << "Invalid public key. Possible MITM attack!!";
                            req->sslcheckfailed = true;

                            struct curl_certinfo *ci;
                            if (curl_easy_getinfo(msg->easy_handle, CURLINFO_CERTINFO, &ci) == CURLE_OK)
                            {
                                LOG_warn << req->getLogName() << "Fake SSL certificate data:";
                                for (int i = 0; i < ci->num_of_certs; i++)
                                {
                                    struct curl_slist *slist = ci->certinfo[i];
                                    while (slist)
                                    {
                                        LOG_warn << req->getLogName() << i << ": " << slist->data;
                                        if (i == 0 && Utils::startswith(slist->data, "Issuer:"))
                                        {
                                            const char* issuer = strstr(slist->data, "CN = ");
                                            if (issuer)
                                            {
                                                issuer += 5;
                                            }
                                            else
                                            {
                                                issuer = strstr(slist->data, "CN=");
                                                if (issuer)
                                                {
                                                    issuer += 3;
                                                }
                                            }

                                            if (issuer)
                                            {
                                                req->sslfakeissuer = issuer;
                                            }
                                        }
                                        slist = slist->next;
                                    }
                                }

                                if (req->sslfakeissuer.size())
                                {
                                    LOG_debug << req->getLogName()
                                              << "Fake certificate issuer: " << req->sslfakeissuer;
                                }
                            }
                        }
                    }
                #endif
                }
                else if (req->protect)
                {
                    pkpErrors = 0;
                }

                long httpstatus;
                curl_easy_getinfo(msg->easy_handle, CURLINFO_RESPONSE_CODE, &httpstatus);
                req->httpstatus = int(httpstatus);
                // Get the used ip address, if any.
                char* resolvedIpAddress = nullptr;
                curl_easy_getinfo(msg->easy_handle, CURLINFO_PRIMARY_IP, &resolvedIpAddress);

                LOG_debug << req->getLogName()
                          << "CURLMSG_DONE with HTTP status: " << req->httpstatus << " from "
                          << (req->httpiohandle ?
                                  (((CurlHttpContext*)req->httpiohandle)->hostname + " - " +
                                   (resolvedIpAddress ? resolvedIpAddress : "")) :
                                  "(unknown) ");
                if (req->httpstatus)
                {
                    if (req->mExpectRedirect && req->isRedirection()) // HTTP 3xx response
                    {
                        char *url = NULL;
                        curl_easy_getinfo(msg->easy_handle, CURLINFO_REDIRECT_URL, &url);
                        if (url)
                        {
                            req->mRedirectURL = url;
                            LOG_debug << req->getLogName() << "Redirected to " << req->mRedirectURL;
                        }
                    }

                    if (req->method == METHOD_NONE && req->httpiohandle)
                    {
                        char *ip = NULL;
                        CurlHttpContext* httpctx = (CurlHttpContext*)req->httpiohandle;
                        if (curl_easy_getinfo(msg->easy_handle, CURLINFO_PRIMARY_IP, &ip) == CURLE_OK
                              && ip && !strstr(httpctx->hostip.c_str(), ip))
                        {
                            LOG_err << req->getLogName() << "cURL has changed the original IP! "
                                    << httpctx->hostip << " -> " << ip;
                            req->in = strstr(ip, ":") ? (string("[") + ip + "]") : string(ip);
                        }
                        else
                        {
                            req->in = httpctx->hostip;
                        }
                        req->httpstatus = 200;
                    }

                    if (req->binary)
                    {
                        LOG_debug << req->getLogName() << "[received "
                                  << (req->buf ? req->bufpos : (int)req->in.size())
                                  << " bytes of raw data]";
                    }
                    else if (req->mChunked)
                    {
                        // Chunked data logging is handled in write_data callback to avoid
                        // duplicate logging. The 'in' field may contain previously received
                        // data that would be logged multiple times if printed here.
                    }
                    else
                    {
                        JSON_NONCHUNK_RECEIVED
                            << req->getLogName() << "Received " << req->in.size() << ": "
                            << MaxDirectMessage(req->in.c_str(),
                                                req->in.size(),
                                                SimpleLogger::getMaxPayloadLogSize())
                            << " (at ds: " << Waiter::ds << ")";
                    }
                }

                // check httpstatus, redirecturl and response length
                m_off_t actualLength = req->buf != nullptr || req->mChunked ?
                                           req->bufpos :
                                           static_cast<m_off_t>(req->in.size());
                req->status =
                    ((req->httpstatus == 200 ||
                      (req->mExpectRedirect && req->isRedirection() && req->mRedirectURL.size())) &&
                     errorCode != CURLE_PARTIAL_FILE &&
                     (req->contentlength < 0 || req->contentlength == actualLength)) ?
                        REQ_SUCCESS :
                        REQ_FAILURE;

                if (req->status == REQ_SUCCESS)
                {
                    dnsok = true;
                    lastdata = Waiter::ds;
                    req->lastdata = Waiter::ds;
                }
                else
                {
                    LOG_warn << req->getLogName() << "REQ_FAILURE."
                             << " Status: " << req->httpstatus << " CURLcode: " << errorCode
                             << "  Content-Length: " << req->contentlength << "  buffer? "
                             << (req->buf != NULL) << "  bufferSize: " << actualLength;
                }

                if (req->httpstatus)
                {
                    success = true;
                }
            }
            else
            {
                req->status = REQ_FAILURE;
            }

            statechange = true;

            // signal if the request has failed due to a DNS error (httpstatus = 0)
            req->mDnsFailure = (req->status == REQ_FAILURE && !req->httpstatus);

            DEBUG_TEST_HOOK_HTTPREQ_FINISH(req->httpstatus,
                                           req->mErrCode,
                                           req->status != REQ_SUCCESS);
        }
        else
        {
            req = NULL;
        }

        curl_multi_remove_handle(curlmhandle, msg->easy_handle);
        curl_easy_cleanup(msg->easy_handle);

        if (req)
        {
            inetstatus(req->httpstatus != 0);

            CurlHttpContext* httpctx = (CurlHttpContext*)req->httpiohandle;
            if (httpctx)
            {
                numconnections[httpctx->d]--;
                pausedrequests[httpctx->d].erase(httpctx->curl);

                curl_slist_free_all(httpctx->headers);
                req->httpiohandle = NULL;

                httpctx->req = NULL;
                delete httpctx;
            }
        }
    }

    result = statechange;
    statechange = false;
    return result;
}

// Measure latency and connect time
void CurlHttpIO::measureLatency(CURL* easy_handle, HttpReq* req)
{
    if (auto httpReqXfer = dynamic_cast<HttpReqXfer*>(req))
    {
        double start_transfer_time = -1;
        double connect_time = -1;

        CURLcode start_transfer_time_res =
            curl_easy_getinfo(easy_handle, CURLINFO_STARTTRANSFER_TIME, &start_transfer_time);
        CURLcode connect_time_res =
            curl_easy_getinfo(easy_handle, CURLINFO_CONNECT_TIME, &connect_time);

        if (start_transfer_time_res == CURLE_OK)
        {
            start_transfer_time *= 1000; // Convert to milliseconds
            httpReqXfer->mStartTransferTime = start_transfer_time;
        }
        else
        {
            LOG_warn << "Failed to get start transfer time info: "
                     << curl_easy_strerror(start_transfer_time_res);
        }

        if (connect_time_res == CURLE_OK)
        {
            connect_time *= 1000; // Convert to milliseconds
            httpReqXfer->mConnectTime = connect_time;
        }
        else
        {
            LOG_warn << "Failed to get connect time info: " << curl_easy_strerror(connect_time_res);
        }

        LOG_verbose << "Connect time and start transfer latency for request " << req->getLogName()
                    << ": " << connect_time << " ms - " << start_transfer_time << " ms";
    }
}

// callback for incoming HTTP payload
void CurlHttpIO::send_pending_requests()
{
    while (pendingrequests.size())
    {
        CurlHttpContext* httpctx = pendingrequests.front();
        if (httpctx->req)
        {
            send_request(httpctx);
        }
        else
        {
            delete httpctx;
        }

        pendingrequests.pop();
    }
}

void CurlHttpIO::drop_pending_requests()
{
    while (pendingrequests.size())
    {
        CurlHttpContext* httpctx = pendingrequests.front();
        if (httpctx->req)
        {
            httpctx->req->status = REQ_FAILURE;
            httpctx->req->httpiohandle = NULL;
            statechange = true;
        }

        httpctx->req = NULL;
        delete httpctx;
        pendingrequests.pop();
    }
}

size_t CurlHttpIO::read_data(void* ptr, size_t size, size_t nmemb, void* source)
{
    const char *buf;
    size_t totalsize;
    HttpReq *req = (HttpReq*)source;
    CurlHttpContext* httpctx = (CurlHttpContext*)req->httpiohandle;
    size_t len = size * nmemb;
    CurlHttpIO* httpio = (CurlHttpIO*)req->httpio;

    if (httpctx->data)
    {
        buf = httpctx->data;
        totalsize = httpctx->len;
    }
    else
    {
        buf = req->out->data();
        totalsize = req->out->size();
    }

    buf += req->outpos;
    size_t nread = totalsize - req->outpos;
    if (nread > len)
    {
        nread = len;
    }

    if (!nread)
    {
        return 0;
    }

    req->lastdata = Waiter::ds;

    if (httpio->maxspeed[PUT])
    {
        bool isApi = (req->type == REQ_JSON);
        if (!isApi)
        {
            long maxbytes = long( ((httpio->maxspeed[PUT] - httpio->uploadSpeed) * SpeedController::SPEED_MEAN_CIRCULAR_BUFFER_SIZE_SECONDS) - httpio->partialdata[PUT] );
            if (maxbytes <= 0)
            {
                httpio->pausedrequests[PUT].insert(httpctx->curl);
                httpio->arerequestspaused[PUT] = true;
                return CURL_READFUNC_PAUSE;
            }

            if (nread > (size_t)maxbytes)
            {
                nread = static_cast<size_t>(maxbytes);
            }
            httpio->partialdata[PUT] += nread;
        }
    }

    memcpy(ptr, buf, nread);
    req->outpos += nread;
    // LOG_debug << req->getLogName() << "Supplying " << nread << " bytes to cURL to send";
    return nread;
}

size_t CurlHttpIO::write_data(void* ptr, size_t size, size_t nmemb, void* target)
{
    size_t len = size * nmemb;
    HttpReq *req = (HttpReq*)target;
    CurlHttpIO* httpio = (CurlHttpIO*)req->httpio;
    if (httpio)
    {
        if (httpio->maxspeed[GET])
        {
            CurlHttpContext* httpctx = (CurlHttpContext*)req->httpiohandle;
            bool isUpload = (httpctx->data ? httpctx->len : req->out->size()) > 0;
            bool isApi = (req->type == REQ_JSON);
            if (!isApi && !isUpload)
            {
                if ((httpio->downloadSpeed +
                     ((httpio->partialdata[GET] + static_cast<m_off_t>(len)) /
                      static_cast<m_off_t>(
                          SpeedController::SPEED_MEAN_CIRCULAR_BUFFER_SIZE_SECONDS))) >
                    httpio->maxspeed[GET])
                {
                    httpio->pausedrequests[GET].insert(httpctx->curl);
                    httpio->arerequestspaused[GET] = true;
                    return CURL_WRITEFUNC_PAUSE;
                }
                httpio->partialdata[GET] += static_cast<m_off_t>(len);
            }
        }

        if (len)
        {
            req->put(ptr, len, true);
            // Chunked data is logged here when written since chunks are not
            // consumed immediately upon receipt, avoiding duplicate logging.
            if (req->mChunked)
            {
                const size_t chunkOffset =
                    static_cast<size_t>(req->bufpos) - static_cast<size_t>(len);
                JSON_CHUNK_RECEIVED
                    << req->getLogName() << "Received chunk " << len << " (offset " << chunkOffset
                    << "/" << req->contentlength << "): "
                    << ChunkedDirectMessage{static_cast<const char*>(ptr),
                                            static_cast<size_t>(len),
                                            chunkOffset,
                                            static_cast<long long>(req->contentlength),
                                            SimpleLogger::getMaxPayloadLogSize()}
                    << " (at ds: " << Waiter::ds << ")";
            }
        }

        httpio->lastdata = Waiter::ds;
        req->lastdata = Waiter::ds;
    }

    return static_cast<size_t>(len);
}

// set contentlength according to Original-Content-Length header
size_t CurlHttpIO::check_header(const char* ptr, size_t size, size_t nmemb, void* target)
{
    HttpReq *req = (HttpReq*)target;
    size_t len = size * nmemb;
    // HEADER can end in \r\n (protocol specs) or \n (also accepted)
    unsigned endChars = std::invoke(
        [&ptr, &len]() -> unsigned
        {
            if (Utils::endswith(ptr, len, "\r\n", 2))
                return 2;
            if (Utils::endswith(ptr, len, "\n", 1))
                return 1;
            return 0;
        });

    if (len > endChars)
    {
        NET_verbose << req->getLogName() << "Header: " << std::string(ptr, len - endChars);
    }

    // 2 -> "\r\n" 1 -> "\n"
    assert(endChars == 2u || endChars == 1u);
    const char* val = nullptr;
    if (Utils::startswith(ptr, "HTTP/"))
    {
        req->processStatusLine(ptr, len - endChars);
        return size * nmemb;
    }
    else if ((val = Utils::startswith(ptr, "Content-Length:")) != nullptr)
    {
        if (req->contentlength < 0)
        {
            req->setcontentlength(atoll(val));
        }
    }
    else if ((val = Utils::startswith(ptr, "Original-Content-Length:")) != nullptr)
    {
        req->setcontentlength(atoll(val));
    }
    else if ((val = Utils::startswith(ptr, "X-MEGA-Time-Left:")) != nullptr)
    {
        req->timeleft = atol(val);
    }
    else if ((val = Utils::startswith(ptr, "Content-Type:")) != nullptr)
    {
        req->contenttype.assign(val, len - 15); // length of "Content-Type:" + 2
    }
    else if ((val = Utils::startswith(ptr, "X-Hashcash:")) != nullptr)
    {
        const char* end = ptr + len - 3; // point to the char before CRLF terminator
        if (end - val < 4) // minimum hashcash len is 5
        {
            LOG_warn << req->getLogName() << "Ignoring too short X-Hashcash header";
            return len;
        }
        // trim trailing CRLF, from right to left, up to end of "X-Hashcash:"
        while (end > val && *end < ' ')
            end--;
        assert(end - val >= 0);
        string buffer{val, static_cast<size_t>((end - val) + 1)};
        LOG_warn << req->getLogName() << "X-Hashcash received:" << buffer;

        // Example of hashcash header
        // 1:100:1731410499:RUvIePV2PNO8ofg8xp1aT5ugBcKSEzwKoLBw9o4E6F_fmn44eC3oMpv388UtFl2K
        // <version>:<easiness>:<timestamp>:<b64token>

        std::stringstream ss(buffer);
        vector<string> hc;
        for (size_t i = 0; i < 4; i++)
        {
            string buf;
            if (!getline(ss, buf, ':'))
                break;
            hc.push_back(std::move(buf));
        }
        if (hc.size() != 4 // incomplete data
            || stoi(hc[0]) != 1 // header version
            || stoi(hc[1]) < 0 || stoi(hc[1]) > 255 // invalid easiness [0, 255]
            || hc[3].size() != 64)  // token is 64 chars in B64
        {
            req->mHashcashToken.clear();
        }
        else
        {
            req->mHashcashToken = hc[3].substr(0, 64);
            req->mHashcashEasiness = static_cast<uint8_t>(stoi(hc[1]));
        }
    }
    else
    {
        return len;
    }

    if (req->httpio)
    {
        req->httpio->lastdata = Waiter::ds;
        req->lastdata = Waiter::ds;
    }

    return len;
}

int CurlHttpIO::seek_data(void *userp, curl_off_t offset, int origin)
{
    HttpReq *req = (HttpReq*)userp;
    CurlHttpContext* httpctx = (CurlHttpContext*)req->httpiohandle;
    curl_off_t newoffset;
    size_t totalsize;

    if (httpctx->data)
    {
        totalsize = httpctx->len;
    }
    else
    {
        totalsize = req->out->size();
    }

    if (!fitsInCurlOffT(totalsize))
    {
        LOG_err << "Payload size cannot be represented by curl_off_t: " << totalsize;
        return CURL_SEEKFUNC_FAIL;
    }

    switch (origin)
    {
    case SEEK_SET:
        newoffset = offset;
        break;
    case SEEK_CUR:
        newoffset = static_cast<curl_off_t>(req->outpos) + offset;
        break;
    case SEEK_END:
        newoffset = static_cast<curl_off_t>(totalsize) + offset;
        break;
    default:
        LOG_err << "Invalid origin in seek function: " << origin;
        return CURL_SEEKFUNC_FAIL;
    }

    if (newoffset > static_cast<curl_off_t>(totalsize) || newoffset < 0)
    {
        LOG_err << "Invalid offset " << origin << " " << offset << " " << totalsize
                << " " << req->outbuf << " " << newoffset;
        return CURL_SEEKFUNC_FAIL;
    }
    req->outpos = static_cast<size_t>(newoffset);
    LOG_debug << "Successful seek to position " << newoffset << " of " << totalsize;
    return CURL_SEEKFUNC_OK;
}

int CurlHttpIO::socket_callback(CURL *, curl_socket_t s, int what, void *userp, void *, direction_t d)
{
    CurlHttpIO *httpio = (CurlHttpIO *)userp;
    SockInfoMap &socketmap = httpio->curlsockets[d];

    if (what == CURL_POLL_REMOVE)
    {
        auto it = socketmap.find(s);
        if (it != socketmap.end())
        {
            LOG_debug << "Removing socket " << s;

#if defined(_WIN32)
            it->second.closeEvent();
#endif
            it->second.mode = 0;
        }
    }
    else
    {
        auto it = socketmap.find(s);
        if (it == socketmap.end())
        {
            LOG_debug << "Adding curl socket " << s << " to " << what;
#ifdef WIN32
            auto pair = socketmap.emplace(s, SockInfo(httpio->mSocketsWaitEvent));
#else
            auto pair = socketmap.emplace(s, SockInfo());
#endif
            it = pair.first;
        }
        else
        {
            // Networking seems to be fine after performance improvments, no need for this logging anymore - but keep it in comments for a while to inform people debugging older logs
            //LOG_debug << "Setting curl socket " << s << " to " << what;
        }

        auto& info = it->second;
        info.fd = s;
        info.mode = what;
#if defined(_WIN32)
        info.createAssociateEvent();

        if (what & CURL_POLL_OUT)
        {
            info.signalledWrite = true;
        }
#endif
    }

    return 0;
}

// CURL doco: When set, this callback function gets called by libcurl when the socket has been
// created, but before the connect call to allow applications to change specific socket options.The
// callback's purpose argument identifies the exact purpose for this particular socket:
int CurlHttpIO::sockopt_callback([[maybe_unused]] void* clientp, curl_socket_t, curlsocktype)
{
    return CURL_SOCKOPT_OK;
}

int CurlHttpIO::api_socket_callback(CURL *e, curl_socket_t s, int what, void *userp, void *socketp)
{
    return socket_callback(e, s, what, userp, socketp, API);
}

int CurlHttpIO::download_socket_callback(CURL *e, curl_socket_t s, int what, void *userp, void *socketp)
{
    return socket_callback(e, s, what, userp, socketp, GET);
}

int CurlHttpIO::upload_socket_callback(CURL *e, curl_socket_t s, int what, void *userp, void *socketp)
{
    return socket_callback(e, s, what, userp, socketp, PUT);
}

int CurlHttpIO::timer_callback(CURLM *, long timeout_ms, void *userp, direction_t d)
{
    CurlHttpIO *httpio = (CurlHttpIO *)userp;
    //auto oldValue = httpio->curltimeoutreset[d];
    if (timeout_ms < 0)
    {
        httpio->curltimeoutreset[d] = -1;
    }
    else
    {
        m_time_t timeoutds = timeout_ms / 100;
        if (timeout_ms % 100)
        {
            timeoutds++;
        }

        httpio->curltimeoutreset[d] = Waiter::ds + timeoutds;
    }

    // Networking seems to be fine after performance improvments, no need for this logging anymore - but keep it in comments for a while to inform people debugging older logs
    //if (oldValue != httpio->curltimeoutreset[d])
    //{
    //    LOG_debug << "Set cURL timeout[" << d << "] to " << httpio->curltimeoutreset[d] << " from " << timeout_ms << "(ms) at ds: " << Waiter::ds;
    //}
    return 0;
}

int CurlHttpIO::api_timer_callback(CURLM *multi, long timeout_ms, void *userp)
{
    return timer_callback(multi, timeout_ms, userp, API);
}

int CurlHttpIO::download_timer_callback(CURLM *multi, long timeout_ms, void *userp)
{
    return timer_callback(multi, timeout_ms, userp, GET);
}

int CurlHttpIO::upload_timer_callback(CURLM *multi, long timeout_ms, void *userp)
{
    return timer_callback(multi, timeout_ms, userp, PUT);
}

#ifdef USE_OPENSSL
CURLcode CurlHttpIO::ssl_ctx_function(CURL*, void* sslctx, void*req)
{
    SSL_CTX_set_cert_verify_callback((SSL_CTX*)sslctx, cert_verify_callback, req);
    return CURLE_OK;
}

#if (OPENSSL_VERSION_NUMBER < 0x10100000L) || defined (LIBRESSL_VERSION_NUMBER)
   #define X509_STORE_CTX_get0_cert(ctx) (ctx->cert)
   #define X509_STORE_CTX_get0_untrusted(ctx) (ctx->untrusted)
   #define EVP_PKEY_get0_DSA(_pkey_) ((_pkey_)->pkey.dsa)
   #define EVP_PKEY_get0_RSA(_pkey_) ((_pkey_)->pkey.rsa)
#endif

#if (OPENSSL_VERSION_NUMBER < 0x1010100fL) || defined (LIBRESSL_VERSION_NUMBER)
const BIGNUM *RSA_get0_n(const RSA *rsa)
{
#if (OPENSSL_VERSION_NUMBER < 0x10100000L) || defined (LIBRESSL_VERSION_NUMBER)
    return rsa->n;
#else
    const BIGNUM *result;
    RSA_get0_key(rsa, &result, NULL, NULL);
    return result;
#endif
}

const BIGNUM *RSA_get0_e(const RSA *rsa)
{
#if (OPENSSL_VERSION_NUMBER < 0x10100000L) || defined (LIBRESSL_VERSION_NUMBER)
    return rsa->e;
#else
    const BIGNUM *result;
    RSA_get0_key(rsa, NULL, &result, NULL);
    return result;
#endif
}

const BIGNUM *RSA_get0_d(const RSA *rsa)
{
#if (OPENSSL_VERSION_NUMBER < 0x10100000L) || defined (LIBRESSL_VERSION_NUMBER)
    return rsa->d;
#else
    const BIGNUM *result;
    RSA_get0_key(rsa, NULL, NULL, &result);
    return result;
#endif
}
#endif

// SSL public key pinning
int CurlHttpIO::cert_verify_callback(X509_STORE_CTX* ctx, void* req)
{
    HttpReq *request = (HttpReq *)req;
    CurlHttpIO *httpio = (CurlHttpIO *)request->httpio;
    unsigned char buf[sizeof(APISSLMODULUS1) - 1];
    int ok = 0;

    if (httpio->disablepkp)
    {
        LOG_warn << "Public key pinning disabled.";
        return 1;
    }

    EVP_PKEY* evp = X509_PUBKEY_get(X509_get_X509_PUBKEY(X509_STORE_CTX_get0_cert(ctx)));
    if (evp && EVP_PKEY_id(evp) == EVP_PKEY_RSA)
    {
        // get needed components of RSA key:
        // n: modulus common to both public and private key;
        // e: public exponent.
#if OPENSSL_VERSION_NUMBER < 0x30000000L
        const rsa_st* rsaKey = EVP_PKEY_get0_RSA(evp);
        const BIGNUM* rsaN = RSA_get0_n(rsaKey);
        const BIGNUM* rsaE = RSA_get0_e(rsaKey);
        bool rsaOk = true;
#else
        BIGNUM* rsaN = nullptr;
        BIGNUM* rsaE = nullptr;
        bool rsaOk = EVP_PKEY_get_bn_param(evp, "n", &rsaN) &&
                     EVP_PKEY_get_bn_param(evp, "e", &rsaE);

        // ensure cleanup
        std::unique_ptr<BIGNUM, decltype(&BN_free)> nCleanup(rsaN, &BN_free);
        std::unique_ptr<BIGNUM, decltype(&BN_free)> eCleanup(rsaE, &BN_free);
#endif

        if (rsaOk &&
            BN_num_bytes(rsaN) == sizeof APISSLMODULUS1 - 1 &&
            BN_num_bytes(rsaE) == sizeof APISSLEXPONENT - 1)
        {
            BN_bn2bin(rsaN, buf);

            // check the public key matches for the URL of the connection (API or SFU-stats)
            if ((Utils::startswith(request->posturl, httpio->APIURL) &&
                 (!memcmp(buf, APISSLMODULUS1, sizeof APISSLMODULUS1 - 1) ||
                  !memcmp(buf, APISSLMODULUS2, sizeof APISSLMODULUS2 - 1))) ||
                (Utils::startswith(request->posturl, MegaClient::SFUSTATSURL) &&
                 (!memcmp(buf, SFUSTATSSSLMODULUS, sizeof SFUSTATSSSLMODULUS - 1) ||
                  !memcmp(buf, SFUSTATSSSLMODULUS2, sizeof SFUSTATSSSLMODULUS2 - 1))))
            {
                BN_bn2bin(rsaE, buf);

                if (!memcmp(buf, APISSLEXPONENT, sizeof APISSLEXPONENT - 1))
                {
                    LOG_debug << "SSL public key OK";
                    ok = 1;
                }
            }
            else
            {
                LOG_warn << "Public key mismatch for " << request->posturl;
            }
        }
        else
        {
            LOG_warn << "Public key size mismatch " << BN_num_bytes(rsaN) << " " << BN_num_bytes(rsaE);
        }
    }
    else
    {
        LOG_warn << "Public key not found";
    }

    EVP_PKEY_free(evp);

    if (!ok)
    {
        httpio->pkpErrors++;
        LOG_warn << "Invalid public key?";

        if (httpio->pkpErrors == 3)
        {
            httpio->pkpErrors = 0;

            LOG_err << "Invalid public key. Possible MITM attack!!";
            request->sslcheckfailed = true;
            request->sslfakeissuer.resize(256);
            int len = X509_NAME_get_text_by_NID (X509_get_issuer_name (X509_STORE_CTX_get0_cert(ctx)),
                                                 NID_commonName,
                                                 (char *)request->sslfakeissuer.data(),
                                                 int(request->sslfakeissuer.size()));
            request->sslfakeissuer.resize(len > 0 ? static_cast<size_t>(len) : 0);
            LOG_debug << "Fake certificate issuer: " << request->sslfakeissuer;
        }
    }

    return ok;
}
#endif

void CurlHttpIO::addDnsResolution(
    CURL* curl,
    std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)>& dnsList,
    const string& host,
    const string& ips,
    const int port)
{
    string curlListEntry = host + ":" + std::to_string(port) + ":" + ips;
    dnsList.reset(curl_slist_append(dnsList.release(), curlListEntry.c_str()));

    curl_easy_setopt(curl, CURLOPT_RESOLVE, dnsList.get());
}

bool crackURI(const string& uri, string& scheme, string& host, int& port)
{
    if (uri.empty())
        return false;

    port = 0;
    scheme.clear();
    host.clear();

    size_t starthost, endhost = 0, startport, endport;

    starthost = uri.find("://");

    if (starthost != string::npos)
    {
        scheme = uri.substr(0, starthost);
        starthost += 3;
    }
    else
    {
        starthost = 0;
    }

    if (uri[starthost] == '[' && uri.size() > 0)
    {
        starthost++;
    }

    startport = uri.find("]:", starthost);

    if (startport == string::npos)
    {
        startport = uri.find(":", starthost);

        if (startport != string::npos)
        {
            endhost = startport;
        }
    }
    else
    {
        endhost = startport;
        startport++;
    }

    if (startport != string::npos)
    {
        startport++;

        endport = uri.find("/", startport);

        if (endport == string::npos)
        {
            endport = uri.size();
        }

        if (endport <= startport || endport - startport > 5)
        {
            port = -1;
        }
        else
        {
            for (size_t i = startport; i < endport; i++)
            {
                int c = uri.data()[i];

                if (c < '0' || c > '9')
                {
                    port = -1;
                    break;
                }
            }
        }

        if (!port)
        {
            port = atoi(uri.data() + startport);

            if (port > 65535)
            {
                port = -1;
            }
        }
    }
    else
    {
        endhost = uri.find("]/", starthost);

        if (endhost == string::npos)
        {
            endhost = uri.find("/", starthost);

            if (endhost == string::npos)
            {
                endhost = uri.size();
            }
        }
    }

    if (!port)
    {
        if (!scheme.compare("https"))
        {
            port = 443;
        }
        else if (!scheme.compare("http"))
        {
            port = 80;
        }
        else if (!scheme.compare(0, 5, "socks"))
        {
            port = 1080;
        }
        else
        {
            port = -1;
        }
    }

    host = uri.substr(starthost, endhost - starthost);

    if (port <= 0 || starthost == string::npos || starthost >= endhost)
    {
        port = 0;
        scheme.clear();
        host.clear();
        return false;
    }

    return true;
}

static bool isValidIPAddress(const std::string& string, int type)
{
    // Sanity.
    assert(type == AF_INET || type == AF_INET6);

    // Throwaway buffer: Necessary for parsing.
    union
    {
        struct in_addr inaddr;
        struct in6_addr in6addr;
    } buffer;

    // Try and parse the provided address string.
    return inet_pton(type, string.data(), &buffer) > 0;
}

bool isValidIPv4Address(const std::string& string)
{
    return isValidIPAddress(string, AF_INET);
}

bool isValidIPv6Address(const std::string& string)
{
    return isValidIPAddress(string, AF_INET6);
}

#ifdef MEGA_USE_WSUPLOAD
void CurlHttpIO::configureWsEasy(CURL* easy, bool isPostJson)
{
    LOG_debug << "[CurlHttpIO::configureWsEasy] BEGIN [easy=" << (void*)easy
              << "] [isPostJson=" << isPostJson << "] [this = " << this << "]";
    assert(easy);
    // One coherent copy of the client-owned configuration (SDK-6476): this runs on a pool
    // worker while setproxy()/disconnect() may be rewriting these members on the client thread.
    // Copy by value under the lock, then hand the copies to libcurl (it duplicates every string
    // option at curl_easy_setopt time, so the copies may die before curl_easy_perform).
    const NetConfigSnapshot cfg = netConfigSnapshot();
    // Share the DNS/SSL-session caches (curlsh carries lock callbacks; this runs on pool workers)
    curl_easy_setopt(easy, CURLOPT_SHARE, curlsh);
    // Bound the shared DNS cache, including libcurl's negative entries (see meganet.h).
    curl_easy_setopt(easy, CURLOPT_DNS_CACHE_TIMEOUT, kDnsCacheTimeoutSecs);
    curl_easy_setopt(easy, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(easy, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(easy, CURLOPT_USERAGENT, cfg.useragent.c_str());

    if (isPostJson)
    {
        curl_easy_setopt(easy, CURLOPT_HTTPHEADER, contenttypejson);
        curl_easy_setopt(easy, CURLOPT_LOW_SPEED_TIME, 30L);
        curl_easy_setopt(easy, CURLOPT_LOW_SPEED_LIMIT, 1L);
        return;
    }

    // WebSocket lane
    curl_easy_setopt(easy, CURLOPT_CONNECT_ONLY, 2L); // enable WS
    curl_easy_setopt(easy, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1);
#ifdef CURLOPT_SSL_ENABLE_ALPN
    curl_easy_setopt(easy, CURLOPT_SSL_ENABLE_ALPN, 0L);
#endif
#ifdef CURLOPT_SSL_ENABLE_NPN
    curl_easy_setopt(easy, CURLOPT_SSL_ENABLE_NPN, 0L);
#endif
#ifdef CURLOPT_PROTOCOLS
    curl_easy_setopt(easy, CURLOPT_PROTOCOLS, CURLPROTO_WS | CURLPROTO_WSS);
    curl_easy_setopt(easy, CURLOPT_REDIR_PROTOCOLS, CURLPROTO_WS | CURLPROTO_WSS);
#endif
    curl_easy_setopt(easy, CURLOPT_TCP_KEEPALIVE, 1L);
    curl_easy_setopt(easy, CURLOPT_TCP_KEEPIDLE, 90L);
    curl_easy_setopt(easy, CURLOPT_TCP_KEEPINTVL, 60L);

    // Respect current proxy/DNS settings
    if (!cfg.dnsservers.empty())
        curl_easy_setopt(easy, CURLOPT_DNS_SERVERS, cfg.dnsservers.c_str());

    // Apply proxy if configured (same logic as send_request; abbreviated)
    if (cfg.proxyip.size())
    {
        if (!cfg.proxyschema.size() || !cfg.proxyschema.compare(0, 4, "http"))
            curl_easy_setopt(easy, CURLOPT_PROXYTYPE, CURLPROXY_HTTP);
        else if (!cfg.proxyschema.compare(0, 5, "socks"))
            curl_easy_setopt(easy, CURLOPT_PROXYTYPE, CURLPROXY_SOCKS5_HOSTNAME);

        curl_easy_setopt(easy, CURLOPT_PROXY, cfg.proxyip.c_str());
        curl_easy_setopt(easy, CURLOPT_PROXYAUTH, CURLAUTH_ANY);
        if (cfg.proxyusername.size())
        {
            curl_easy_setopt(easy, CURLOPT_PROXYUSERNAME, cfg.proxyusername.c_str());
            curl_easy_setopt(easy, CURLOPT_PROXYPASSWORD, cfg.proxypassword.c_str());
        }
        // For WSS via HTTP proxies:
        curl_easy_setopt(easy, CURLOPT_HTTPPROXYTUNNEL, 1L);
    }
    else if (cfg.proxytype == Proxy::NONE)
    {
        curl_easy_setopt(easy, CURLOPT_PROXY, "");
    }

    // gfs userstorage hosts are never pinned or CA-verified (data is
    // E2E-encrypted; the upload URL is a capability from the pinned API
    // channel). Match send_request's trust model for these hosts.
    curl_easy_setopt(easy, CURLOPT_SSL_VERIFYPEER, 0L);
    curl_easy_setopt(easy, CURLOPT_SSL_VERIFYHOST, 0L);
    curl_easy_setopt(easy, CURLOPT_CAINFO, NULL);
    curl_easy_setopt(easy, CURLOPT_CAPATH, NULL);

    LOG_debug << "[CurlHttpIO::configureWsEasy] END [easy=" << (void*)easy
              << "] [isPostJson=" << isPostJson << "] [this = " << this << "]";
}

ws::WsCurlHandles CurlHttpIO::wsHandshake(const std::string& url,
                                          long timeoutMs,
                                          std::string* err,
                                          const std::atomic<bool>* stopFlag)
{
    LOG_debug << "[CurlHttpIO::wsHandshake] BEGIN [url=" << url << "] [timeoutMs=" << timeoutMs
              << "] [this = " << this << "] [urlh=" << ws::wsUrlHash8(url) << "]";

#ifdef MEGASDK_DEBUG_TEST_HOOKS_ENABLED
    bool forceFailure = false;
    std::string hookErr;
    DEBUG_TEST_HOOK_WS_HANDSHAKE(url, timeoutMs, hookErr, forceFailure);
    if (forceFailure)
    {
        if (err)
            *err = hookErr.empty() ? "debug forced WS handshake failure" : hookErr;
        return {};
    }
#endif

    // The pair is created, configured, driven and (on failure) destroyed on this thread. On
    // success it is returned still paired: the easy handle must stay added to the multi handle
    // (ws_curl_handles.h, "Resident").
    ws::WsCurlHandles h;
    h.easy = curl_easy_init();
    if (!h.easy)
    {
        if (err)
            *err = "curl_easy_init failed";
        return {};
    }

    char ebuf[CURL_ERROR_SIZE] = {0};
    curl_easy_setopt(h.easy, CURLOPT_ERRORBUFFER, ebuf);
    configureWsEasy(h.easy, /*isPostJson*/ false);
    curl_easy_setopt(h.easy, CURLOPT_URL, url.c_str());
    // A cancellation or timeout that lands during name resolution must not make the cleanup
    // below join the resolver thread. curl <= 8.19 reads this per easy handle; curl >= 8.20
    // only honours the multi-level CURLMOPT_QUICK_EXIT set after curl_multi_init() below.
    curl_easy_setopt(h.easy, CURLOPT_QUICK_EXIT, 1L);
    if (timeoutMs > 0)
    {
        // Bound the connect leg (DNS, TCP, proxy, TLS) and, on curl < 8.17, the WS upgrade
        // too. From 8.17.0 libcurl no longer times a connected CONNECT_ONLY transfer; the SDK
        // deadline in the loop below bounds the upgrade there. Without an overall bound the
        // upgrade leg is unbounded under loss and outruns the worker baton (ws_conn.cpp),
        // which abandons a handshake that still completes on the client thread -> wasted
        // client-thread seconds (root_cause.md S3a). 15s is generous: a clean handshake is
        // <1s, so this never trips on a good link (clean-network no-op).
        curl_easy_setopt(h.easy, CURLOPT_CONNECTTIMEOUT_MS, timeoutMs);
        curl_easy_setopt(h.easy, CURLOPT_TIMEOUT_MS, timeoutMs);
    }

    h.multi = curl_multi_init();
    if (!h.multi)
    {
        if (err)
            *err = "curl_multi_init failed";
        ws::destroyWsCurlHandles(h);
        return {};
    }
    // curl >= 8.20 runs the threaded resolver as a per-multi pool: only the multi-level flag
    // keeps curl_multi_cleanup from joining a resolver thread stuck in getaddrinfo (the easy
    // CURLOPT_QUICK_EXIT above is what curl_easy_perform copies to its own multi, lib/easy.c).
    // Set by value when the headers predate it, so a build against older headers still gets it
    // from a newer runtime libcurl; an older runtime answers CURLM_UNKNOWN_OPTION (harmless).
#if LIBCURL_VERSION_NUM >= 0x081400
    (void)curl_multi_setopt(h.multi, CURLMOPT_QUICK_EXIT, 1L);
#else
    (void)curl_multi_setopt(h.multi, static_cast<CURLMoption>(CURLOPTTYPE_LONG + 21), 1L);
#endif
    if (const CURLMcode mc = curl_multi_add_handle(h.multi, h.easy); mc != CURLM_OK)
    {
        if (err)
            *err = std::string("curl_multi_add_handle failed: ") + curl_multi_strerror(mc);
        LOG_err << "[wsHandshake] FAILED url=" << url << " curl_multi_add_handle mc=" << mc << " "
                << curl_multi_strerror(mc);
        ws::destroyWsCurlHandles(h);
        return {};
    }

    // SDK-owned transfer loop, modelled on the one curl_easy_perform runs internally
    // (lib/easy.c easy_transfer: multi_poll, multi_perform, info_read). Differences: the
    // engine's stop flag is read between libcurl calls; the poll slice is kWsCurlPollSliceMs
    // instead of libcurl's 1000 ms, clamped to the backstop deadline below; and
    // CURLMOPT_QUICK_EXIT is set on this multi explicitly (curl_easy_perform copies it from the
    // easy handle). Because the stop check is SDK code
    // executed between two libcurl calls, it takes effect in every connect phase (DNS, TCP,
    // proxy CONNECT, TLS, HTTP upgrade) regardless of which libcurl states invoke callbacks
    // (curl 8.20.0 stopped invoking the progress callback before the connection is fully
    // established, which is exactly where a black-holed node stalls).
    //
    // Backstop deadline: since curl 8.17.0 libcurl stops applying CURLOPT_TIMEOUT_MS to a
    // CONNECT_ONLY transfer once it is connected (lib/connect.c timeleft_now_ms), so a node that
    // accepts TCP/TLS but never sends the 101 would otherwise keep this loop running until the
    // stop flag is set (forever on the baton path, which passes none, pinning the client
    // thread). The grace keeps libcurl's own timeout, and its error text, first wherever libcurl
    // still enforces it (every phase on 8.14.1; every connect phase, DNS/TCP/proxy/TLS, on
    // 8.17+), and keeps the bound under the baton slack (ws_conn.cpp). The clamp only guards
    // against an absurd MEGA_WS_HANDSHAKE_TIMEOUT_MS override overflowing the time point.
    constexpr long long kMaxHandshakeDeadlineMs = 24LL * 60 * 60 * 1000;
    const bool hasDeadline = timeoutMs > 0;
    const auto deadline =
        std::chrono::steady_clock::now() +
        std::chrono::milliseconds(std::min<long long>(timeoutMs, kMaxHandshakeDeadlineMs) +
                                  ws::kWsCurlPollSliceMs);
    CURLcode rc = CURLE_OK;
    CURLMcode mc = CURLM_OK;
    bool cancelled = false;
    bool completed = false;
    bool deadlineReached = false;
    for (;;)
    {
        if (stopFlag && stopFlag->load(std::memory_order_acquire))
        {
            cancelled = true;
            break;
        }
        int running = 0;
        mc = curl_multi_perform(h.multi, &running);
        if (mc != CURLM_OK)
            break;
        if (!running)
        {
            int queued = 0;
            const CURLMsg* msg = curl_multi_info_read(h.multi, &queued);
            // The single transfer finished: its CURLcode is the handshake result. A missing
            // completion message cannot happen for a handle that stopped running, but never
            // treat it as success.
            rc = (msg && msg->msg == CURLMSG_DONE) ? msg->data.result : CURLE_RECV_ERROR;
            completed = true;
            break;
        }
        int sliceMs = ws::kWsCurlPollSliceMs;
        if (hasDeadline)
        {
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline)
            {
                deadlineReached = true;
                break;
            }
            const auto leftMs =
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count() + 1;
            sliceMs = static_cast<int>(std::min<long long>(sliceMs, leftMs));
        }
        mc = curl_multi_poll(h.multi, nullptr, 0, sliceMs, nullptr);
        if (mc != CURLM_OK)
            break;
    }
    if (deadlineReached)
    {
        // Same classification as libcurl's own timeout (rc 28, "Timeout was reached"), so the
        // FAILED log line and log extractors see no new failure kind (callers only ever see an
        // empty pair); the parenthetical tells the two apart.
        rc = CURLE_OPERATION_TIMEDOUT;
        completed = true;
        snprintf(ebuf,
                 sizeof(ebuf),
                 "WS handshake deadline reached: %ld ms timeout + %d ms grace",
                 timeoutMs,
                 ws::kWsCurlPollSliceMs);
    }

    if (cancelled)
    {
        // Expected cancellation (engine stopping), not a network failure: stay quiet and hand
        // callers a stable, SDK-owned reason.
        if (err)
            *err = kWsHandshakeCancelledErr;
        LOG_debug << "[wsHandshake] cancelled (engine stopping) url=" << url;
        ws::destroyWsCurlHandles(h);
        return {};
    }
    if (mc != CURLM_OK || !completed || rc != CURLE_OK)
    {
        const char* reason = (mc != CURLM_OK) ? curl_multi_strerror(mc) : curl_easy_strerror(rc);
        if (err)
            *err = std::string("handshake failed: ") + reason + " (" + ebuf + ")";
        LOG_err << "[wsHandshake] FAILED url=" << url << " rc=" << rc << " mc=" << mc << " "
                << reason << " (" << ebuf << ")";
        ws::destroyWsCurlHandles(h);
        return {};
    }

    // On success, DETACH from shared state before we hand the pair to the worker thread. The
    // transfer is DONE, so unsetting the share on a handle that stays added to its multi is an
    // ordinary option change; curlsh only shares DNS and TLS sessions, never connections, so
    // the established connection is unaffected.
    curl_easy_setopt(h.easy, CURLOPT_SHARE, nullptr);

    // Drop the stack-local error buffer before the handle outlives this frame:
    // the worker thread keeps using `easy`, and a later error would otherwise have
    // libcurl write into the dangling `ebuf` address.
    curl_easy_setopt(h.easy, CURLOPT_ERRORBUFFER, nullptr);

    LOG_debug << "[CurlHttpIO::wsHandshake] END -> return easy=" << (void*)h.easy
              << " multi=" << (void*)h.multi << " [url=" << url << "] [timeoutMs=" << timeoutMs
              << "] [this = " << this << "]";
    return h;
}
#endif // MEGA_USE_WSUPLOAD

} // namespace
