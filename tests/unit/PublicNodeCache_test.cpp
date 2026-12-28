/**
 * @brief Unitary test for the HTTP server's public node cache
 */

#ifdef HAVE_LIBUV

#include <gtest/gtest.h>

#include <chrono>
#include <megaapi_impl.h>
#include <memory>
#include <string>

using namespace mega;

namespace
{

constexpr std::chrono::minutes TTL{5};

std::unique_ptr<MegaNodePrivate> makePublicNode(MegaHandle h, char keyByte, bool decrypted = true)
{
    const std::string nodekey(FILENODEKEYLENGTH, keyByte);
    const std::string fileattrstring;

    return std::make_unique<MegaNodePrivate>("video.mp4",
                                             MegaNode::TYPE_FILE,
                                             1024,
                                             0,
                                             0,
                                             h,
                                             &nodekey,
                                             &fileattrstring,
                                             nullptr,
                                             nullptr,
                                             INVALID_HANDLE,
                                             INVALID_HANDLE,
                                             nullptr,
                                             nullptr,
                                             true /*isPublic*/,
                                             false /*isForeign*/,
                                             nullptr,
                                             decrypted);
}

std::string base64Handle(MegaNode& node)
{
    return std::unique_ptr<char[]>{node.getBase64Handle()}.get();
}

std::string base64Key(MegaNode& node)
{
    return std::unique_ptr<char[]>{node.getBase64Key()}.get();
}

} // namespace

/**
 * @brief A node requested with the handle and key it was cached with is a hit
 */
TEST(PublicNodeCache, hitWithSameHandleAndKey)
{
    PublicNodeCache cache{16, TTL};
    auto node = makePublicNode(42, 'a');
    cache.put(*node);

    auto copy = cache.getCopy(base64Handle(*node), base64Key(*node));
    ASSERT_TRUE(copy);
    ASSERT_EQ(copy->getHandle(), node->getHandle());
    ASSERT_EQ(base64Key(*copy), base64Key(*node));
}

/**
 * @brief The same handle with a different key is a miss, so the key is validated by the server
 */
TEST(PublicNodeCache, missWithWrongKey)
{
    PublicNodeCache cache{16, TTL};
    auto node = makePublicNode(42, 'a');
    auto wrongKeyNode = makePublicNode(42, 'b');
    cache.put(*node);

    ASSERT_NE(base64Key(*node), base64Key(*wrongKeyNode));
    ASSERT_FALSE(cache.getCopy(base64Handle(*node), base64Key(*wrongKeyNode)));
}

/**
 * @brief The same key with a different handle is a miss
 */
TEST(PublicNodeCache, missWithWrongHandle)
{
    PublicNodeCache cache{16, TTL};
    auto node = makePublicNode(42, 'a');
    auto otherNode = makePublicNode(43, 'a');
    cache.put(*node);

    ASSERT_FALSE(cache.getCopy(base64Handle(*otherNode), base64Key(*node)));
}

/**
 * @brief An expired entry is a miss
 */
TEST(PublicNodeCache, missWhenExpired)
{
    // zero TTL: an entry expires as soon as it is stored
    PublicNodeCache cache{16, std::chrono::steady_clock::duration::zero()};
    auto node = makePublicNode(42, 'a');
    cache.put(*node);

    ASSERT_FALSE(cache.getCopy(base64Handle(*node), base64Key(*node)));
}

/**
 * @brief Clearing the cache drops every entry
 */
TEST(PublicNodeCache, missAfterClear)
{
    PublicNodeCache cache{16, TTL};
    auto node = makePublicNode(42, 'a');
    auto otherNode = makePublicNode(43, 'b');
    cache.put(*node);
    cache.put(*otherNode);

    cache.clear();

    ASSERT_FALSE(cache.getCopy(base64Handle(*node), base64Key(*node)));
    ASSERT_FALSE(cache.getCopy(base64Handle(*otherNode), base64Key(*otherNode)));
}

#endif // HAVE_LIBUV
