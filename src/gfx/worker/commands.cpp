#include "mega/gfx/worker/commands.h"
#include "mega/utils.h"
#include <string>
#include <cassert>

namespace mega {
namespace gfx {

std::unique_ptr<ICommand> ICommand::factory(CommandType type)
{
    switch (type)
    {
#ifdef MEGASDK_DEBUG_TEST_HOOKS_ENABLED
        case CommandType::ABORT:
            return std::make_unique<CommandAbort>();
#endif
        case CommandType::NEW_GFX:
            return std::make_unique<CommandNewGfx>();
        case CommandType::NEW_GFX_RESPONSE:
            return std::make_unique<CommandNewGfxResponse>();
        case CommandType::SHUTDOWN:
            return std::make_unique<CommandShutDown>();
        case CommandType::SHUTDOWN_RESPONSE:
            return std::make_unique<CommandShutDownResponse>();
        case CommandType::HELLO:
            return std::make_unique<CommandHello>();
        case CommandType::HELLO_RESPONSE:
            return std::make_unique<CommandHelloResponse>();
        case CommandType::SUPPORT_FORMATS:
            return std::make_unique<CommandSupportFormats>();
        case CommandType::SUPPORT_FORMATS_RESPONSE:
            return std::make_unique<CommandSupportFormatsResponse>();
        case CommandType::MEDIA_INFO:
            return std::make_unique<CommandMediaInfo>();
        case CommandType::MEDIA_INFO_RESPONSE:
            return std::make_unique<CommandMediaInfoResponse>();
        default:
            assert(false);
            return nullptr;
    }
}

#ifdef MEGASDK_DEBUG_TEST_HOOKS_ENABLED
std::string CommandAbort::serialize() const
{
    return "";
}

bool CommandAbort::unserialize(const std::string& /*data*/)
{
    return true;
}
#endif

std::string CommandShutDown::serialize() const
{
    return "";
}

bool CommandShutDown::unserialize(const std::string& /*data*/)
{
    return true;
}

std::string CommandShutDownResponse::serialize() const
{
    return "";
}

bool CommandShutDownResponse::unserialize(const std::string& /*data*/)
{
    return true;
}

std::string CommandNewGfx::serialize() const
{
    std::string message;
    CacheableWriter writer(message);

    writer.serializestring_u32(Task.Path);
    GfxSerializationHelper::serialize(writer, Task.Dimensions);
    writer.serializestring_u32(Task.Name);

    return message;
}

bool CommandNewGfx::unserialize(const std::string& data)
{
    CacheableReader reader(data);

    // Couldn't deserialize image path.
    if (!reader.unserializestring_u32(Task.Path))
        return false;

    // Couldn't deserialize image dimensions.
    if (!GfxSerializationHelper::unserialize(reader, Task.Dimensions))
        return false;

    // No dimensions specified.
    if (Task.Dimensions.empty())
        return false;

    // Couldn't deserialize name or name is empty.
    if (!reader.unserializestring_u32(Task.Name) || Task.Name.empty())
    {
        // Convenience.
        auto path = LocalPath::fromAbsolutePath(Task.Path);

        // Fallback to name computed from the deserialized path.
        Task.Name = path.leafName().toPath(false);
    }

    // All done.
    return true;
}

std::string CommandNewGfxResponse::serialize() const
{
    std::string toret;
    CacheableWriter writer(toret);
    writer.serializeu32(ErrorCode);
    writer.serializestring_u32(ErrorText);
    GfxSerializationHelper::serialize(writer, Images);
    return toret;
}

bool CommandNewGfxResponse::unserialize(const std::string& data)
{
    CacheableReader reader(data);
    // ErrorCode
    if (!reader.unserializeu32(ErrorCode))
    {
        return false;
    }
    // ErrorText
    if (!reader.unserializestring_u32(ErrorText))
    {
        return false;
    }
    // images
    if (!GfxSerializationHelper::unserialize(reader, Images))
    {
        return false;
    }
    return true;
}

std::string CommandHello::serialize() const
{
    std::string toret;
    CacheableWriter writer(toret);
    writer.serializestring_u32(Text);
    return toret;
}

bool CommandHello::unserialize(const std::string& data)
{
    CacheableReader reader(data);
    // Text
    if (!reader.unserializestring_u32(Text))
    {
        return false;
    }
    return true;
}

std::string CommandHelloResponse::serialize() const
{
    std::string toret;
    CacheableWriter writer(toret);
    writer.serializestring_u32(Text);
    return toret;
}

bool CommandHelloResponse::unserialize(const std::string& data)
{
    CacheableReader reader(data);
    // Text
    if (!reader.unserializestring_u32(Text))
    {
        return false;
    }
    return true;
}

std::string CommandSupportFormats::serialize() const
{
    return "";
}

bool CommandSupportFormats::unserialize(const std::string& /*data*/)
{
    return true;
}

std::string CommandSupportFormatsResponse::serialize() const
{
    std::string toret;
    CacheableWriter writer(toret);
    writer.serializestring_u32(formats);
    writer.serializestring_u32(videoformats);
    return toret;
}

bool CommandSupportFormatsResponse::unserialize(const std::string& data)
{
    CacheableReader reader(data);
    // formats
    if (!reader.unserializestring_u32(formats))
    {
        return false;
    }
    // videoformats
    if (!reader.unserializestring_u32(videoformats))
    {
        return false;
    }
    return true;
}

void GfxSerializationHelper::serialize(CacheableWriter& writer, const GfxDimension& source)
{
    writer.serializeu32(static_cast<uint32_t>(source.w()));
    writer.serializeu32(static_cast<uint32_t>(source.h()));
}

void GfxSerializationHelper::serialize(CacheableWriter& writer, const std::string& source)
{
    writer.serializestring_u32(source);
}

bool GfxSerializationHelper::unserialize(CacheableReader& reader, GfxDimension& target)
{
    uint32_t w = 0;
    if (!reader.unserializeu32(w))
    {
        return false;
    }
    uint32_t h = 0;
    if (!reader.unserializeu32(h))
    {
        return false;
    }
    target.setW(static_cast<int>(w));
    target.setH(static_cast<int>(h));
    return true;
}

bool GfxSerializationHelper::unserialize(CacheableReader& reader, std::string& target)
{
    return reader.unserializestring_u32(target);
}

std::string CommandMediaInfo::serialize() const
{
    std::string toret;
    CacheableWriter writer(toret);
    writer.serializestring_u32(Path);
    return toret;
}

bool CommandMediaInfo::unserialize(const std::string& data)
{
    CacheableReader reader(data);
    // path
    if (!reader.unserializestring_u32(Path))
    {
        return false;
    }
    return true;
}

std::string CommandMediaInfoResponse::serialize() const
{
    std::string toret;
    CacheableWriter writer(toret);
    writer.serializeu32(ErrorCode);
    writer.serializestring_u32(MediaInfo.serialize());
    return toret;
}

bool CommandMediaInfoResponse::unserialize(const std::string& data)
{
    CacheableReader reader(data);
    if (!reader.unserializeu32(ErrorCode))
    {
        return false;
    }

    std::string properties;
    if (!reader.unserializestring_u32(properties))
    {
        return false;
    }

    // A worker that could not extract sends no properties; the caller checks ErrorCode.
    if (ErrorCode)
    {
        return true;
    }

    // The payload comes from the worker process, whose job is parsing untrusted media, so a
    // truncated or malformed response has to be rejected rather than passed on half-read.
    return MediaProperties::deserialize(properties, MediaInfo);
}
}
}
