#include "sdk_server_test_utils.h"

#include "integration_test_utils.h"

unique_ptr<MegaNode> SdkServerTest::createFolder(unsigned int apiIndex,
                                                 const std::string& name,
                                                 MegaNode* parent)
{
    if (parent == nullptr)
    {
        return nullptr;
    }
    MegaHandle handle = SdkTest::createFolder(apiIndex, name.c_str(), parent);
    if (handle == UNDEF)
    {
        return nullptr;
    }
    return std::unique_ptr<MegaNode>(megaApi[apiIndex]->getNodeByHandle(handle));
}

unique_ptr<MegaNode> SdkServerTest::createFolder(unsigned int apiIndex, const std::string& name)
{
    auto rootNode = unique_ptr<MegaNode>(megaApi[apiIndex]->getRootNode());
    return createFolder(apiIndex, name, rootNode.get());
}

unique_ptr<MegaNode> SdkServerTest::uploadFile(unsigned int apiIndex,
                                               const std::string& name,
                                               const std::string& contents,
                                               MegaNode* parent)
{
    deleteFile(name);
    sdk_test::LocalTempFile f(name, contents);
    return sdk_test::uploadFile(megaApi[apiIndex].get(), name, parent);
}

std::optional<ScopedDestructor> scopedHttpServer(MegaApi* api)
{
    if (!api)
        return std::nullopt;

    if (!api->httpServerStart(true, 0))
        return std::nullopt;

    if (!api->httpServerIsRunning())
        return std::nullopt;

    return makeScopedDestructor(
        [api]()
        {
            api->httpServerStop();
        });
}

std::optional<ScopedDestructor> scopedFtpServer(MegaApi* api)
{
    if (!api)
        return std::nullopt;

    if (!api->ftpServerStart(true, 0))
        return std::nullopt;

    if (!api->ftpServerIsRunning())
        return std::nullopt;

    return makeScopedDestructor(
        [api]()
        {
            api->ftpServerStop();
        });
}

namespace
{

struct LocalLinkParts
{
    std::string base;
    std::string token;
    std::string rest;
};

std::optional<LocalLinkParts> splitLocalLink(const std::string& link)
{
    const size_t schemeEndPos = link.find("://");
    if (schemeEndPos == std::string::npos)
    {
        return std::nullopt;
    }

    const size_t pathStartPos = link.find('/', schemeEndPos + 3);
    if (pathStartPos == std::string::npos)
    {
        return std::nullopt;
    }

    const std::string path = link.substr(pathStartPos + 1);
    const size_t tokenEndPos = path.find('/');
    if (tokenEndPos == std::string::npos)
    {
        return std::nullopt;
    }

    return LocalLinkParts{link.substr(0, pathStartPos + 1),
                          path.substr(0, tokenEndPos),
                          path.substr(tokenEndPos + 1)};
}

} // namespace

std::string linkWithoutToken(const std::string& link)
{
    const auto parts = splitLocalLink(link);
    if (!parts)
    {
        return link;
    }

    return parts->base + parts->rest;
}

std::string linkWithToken(const std::string& link, const std::string& token)
{
    const auto parts = splitLocalLink(link);
    if (!parts)
    {
        return link;
    }

    return parts->base + token + "/" + parts->rest;
}

std::string linkToken(const std::string& link)
{
    const auto parts = splitLocalLink(link);
    if (!parts)
    {
        return {};
    }

    return parts->token;
}
