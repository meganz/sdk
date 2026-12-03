/**
 * (c) 2026 by MEGA Privacy Kft, Csomad, Hungary
 *
 * This file is part of the MEGA SDK - Client Access Engine.
 *
 * libcurl >= 8.16 caches FAILED name resolves for half of CURLOPT_DNS_CACHE_TIMEOUT. The SDK
 * keeps one process-wide curl_share holding the DNS cache for the whole CurlHttpIO lifetime, so
 * with libcurl's 60 s default a lookup that failed while offline kept failing from the cache for
 * up to 30 s after connectivity returned. CurlHttpIO::kDnsCacheTimeoutSecs bounds that. These
 * cells pin the contract on the real libcurl the SDK links: a shared DNS cache configured like
 * CurlHttpIO's, a hostname that can never resolve (RFC 6761 ".invalid"), and the
 * "Negative DNS entry" trace libcurl emits when a lookup is answered from a cached failure.
 */

#include "mega.h"

#include <curl/curl.h>
#include <gtest/gtest.h>

#include <chrono>
#include <random>
#include <string>
#include <thread>

namespace
{

// The whole point of the constant is a recovery bound of kDnsCacheTimeoutSecs / 2 after an
// outage. Keep it where it is justified in meganet.h; 0 and -1 have special meanings in libcurl.
static_assert(mega::CurlHttpIO::kDnsCacheTimeoutSecs > 0 &&
                  mega::CurlHttpIO::kDnsCacheTimeoutSecs <= 20,
              "kDnsCacheTimeoutSecs must stay a short positive bound (see meganet.h)");

struct DebugTrace
{
    std::string text;
};

int collectTrace(CURL*, curl_infotype type, char* data, size_t size, void* userp)
{
    if (type == CURLINFO_TEXT)
    {
        static_cast<DebugTrace*>(userp)->text.append(data, size);
    }
    return 0;
}

// libcurl's infof() when a lookup is answered from a cached failure (lib/hostip.c).
bool answeredFromNegativeCache(const DebugTrace& trace)
{
    return trace.text.find("Negative DNS entry") != std::string::npos;
}

// A hostname the resolver must answer with NXDOMAIN (RFC 6761), unique per run so no other
// cache on the host can have seen it.
std::string neverResolvingHost()
{
    std::mt19937_64 rng{std::random_device{}()};
    return "sdk-dns-" + std::to_string(rng()) + ".invalid";
}

// One lookup through `share`, configured like CurlHttpIO configures its easy handles.
CURLcode lookup(CURLSH* share, const std::string& url, long dnsCacheTimeoutSecs, DebugTrace& trace)
{
    CURL* easy = curl_easy_init();
    if (!easy)
    {
        return CURLE_FAILED_INIT;
    }
    curl_easy_setopt(easy, CURLOPT_URL, url.c_str());
    curl_easy_setopt(easy, CURLOPT_SHARE, share);
    curl_easy_setopt(easy, CURLOPT_DNS_CACHE_TIMEOUT, dnsCacheTimeoutSecs);
    curl_easy_setopt(easy, CURLOPT_NOSIGNAL, 1L);
    // Resolve locally: an ambient *_proxy on a CI host would otherwise ship the name to the proxy.
    curl_easy_setopt(easy, CURLOPT_PROXY, "");
    curl_easy_setopt(easy, CURLOPT_CONNECTTIMEOUT_MS, 5000L);
    curl_easy_setopt(easy, CURLOPT_VERBOSE, 1L);
    curl_easy_setopt(easy, CURLOPT_DEBUGFUNCTION, collectTrace);
    curl_easy_setopt(easy, CURLOPT_DEBUGDATA, &trace);

    const CURLcode rc = curl_easy_perform(easy);
    curl_easy_cleanup(easy);
    return rc;
}

class DnsNegativeCacheTest: public ::testing::Test
{
protected:
    void SetUp() override
    {
        ASSERT_EQ(curl_global_init(CURL_GLOBAL_DEFAULT), CURLE_OK);
        mSdkShare = curl_share_init();
        mDefaultShare = curl_share_init();
        ASSERT_TRUE(mSdkShare && mDefaultShare);
        // Same sharing as CurlHttpIO's curlsh (DNS; the TLS session cache is irrelevant here).
        curl_share_setopt(mSdkShare, CURLSHOPT_SHARE, CURL_LOCK_DATA_DNS);
        curl_share_setopt(mDefaultShare, CURLSHOPT_SHARE, CURL_LOCK_DATA_DNS);
        mUrl = "http://" + neverResolvingHost() + "/";
    }

    void TearDown() override
    {
        curl_share_cleanup(mSdkShare);
        curl_share_cleanup(mDefaultShare);
        curl_global_cleanup();
    }

    static constexpr long kSdkTimeout = mega::CurlHttpIO::kDnsCacheTimeoutSecs;
    static constexpr long kLibcurlDefaultTimeout = 60; // CURLOPT_DNS_CACHE_TIMEOUT default

    CURLSH* mSdkShare{nullptr};
    CURLSH* mDefaultShare{nullptr};
    std::string mUrl;
};

} // namespace

// A failed lookup must stop being served from the shared cache within kDnsCacheTimeoutSecs / 2,
// while the libcurl default would still serve the cached failure at that point. Runs ~6 s.
TEST_F(DnsNegativeCacheTest, FailedLookupExpiresWithinHalfTheSdkCacheTimeout)
{
    // 1. Prime both caches with a real resolver failure.
    DebugTrace sdk1, def1;
    const CURLcode rcSdk1 = lookup(mSdkShare, mUrl, kSdkTimeout, sdk1);
    const CURLcode rcDef1 = lookup(mDefaultShare, mUrl, kLibcurlDefaultTimeout, def1);
    if (rcSdk1 != CURLE_COULDNT_RESOLVE_HOST || rcDef1 != CURLE_COULDNT_RESOLVE_HOST)
    {
        GTEST_SKIP() << "resolver did not NXDOMAIN " << mUrl << " (rc " << rcSdk1 << "/" << rcDef1
                     << ", hijacking DNS?)";
    }
    ASSERT_FALSE(answeredFromNegativeCache(sdk1)) << "first lookup cannot be a cache hit";

    // 2. Immediately again: served from the negative entry (this is the libcurl >= 8.16 feature
    //    the SDK constant exists for; older libcurl has no such entry and the test is moot).
    DebugTrace sdk2, def2;
    EXPECT_EQ(lookup(mSdkShare, mUrl, kSdkTimeout, sdk2), CURLE_COULDNT_RESOLVE_HOST);
    EXPECT_EQ(lookup(mDefaultShare, mUrl, kLibcurlDefaultTimeout, def2),
              CURLE_COULDNT_RESOLVE_HOST);
    if (!answeredFromNegativeCache(sdk2))
    {
        GTEST_SKIP() << "libcurl " << LIBCURL_VERSION << " does not cache negative resolves";
    }
    EXPECT_TRUE(answeredFromNegativeCache(def2));

    // 3. Past the SDK bound (negative entries live for HALF the timeout), the SDK-configured
    //    cache must ask the resolver again, i.e. recover as soon as the network is back...
    std::this_thread::sleep_for(std::chrono::seconds(kSdkTimeout / 2 + 1));

    DebugTrace sdk3;
    EXPECT_EQ(lookup(mSdkShare, mUrl, kSdkTimeout, sdk3), CURLE_COULDNT_RESOLVE_HOST);
    EXPECT_FALSE(answeredFromNegativeCache(sdk3))
        << "cached failure still served " << (kSdkTimeout / 2 + 1)
        << " s later; CURLOPT_DNS_CACHE_TIMEOUT=" << kSdkTimeout << " is not bounding it";

    // ... whereas the libcurl default still answers from the stale failure (the regression).
    DebugTrace def3;
    EXPECT_EQ(lookup(mDefaultShare, mUrl, kLibcurlDefaultTimeout, def3),
              CURLE_COULDNT_RESOLVE_HOST);
    EXPECT_TRUE(answeredFromNegativeCache(def3))
        << "libcurl default no longer caches failures for 30 s; revisit kDnsCacheTimeoutSecs";
}
