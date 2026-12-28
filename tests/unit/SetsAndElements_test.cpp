/**
 * (c) 2026 by Mega Limited, Wellsford, New Zealand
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

// Unit tests for parsing + decrypting Sets / Elements as received in the
// "aft" (public Set preview) and "aesp" (fetchnodes) responses.
//
// The main scenario covered here: the owner of a shared Set controls both the
// Element key and the node attributes delivered to the recipient. An Element key
// of a length other than 16/32 bytes used to make the recipient dereference a
// null SymmCipher while decrypting the node attributes. These tests feed such
// payloads through MegaClient::readSetsAndElements and expect the offending
// Element (or Set) to be dropped, with everything else untouched.

#include "utils.h"

#include <gtest/gtest.h>
#include <mega/base64.h>
#include <mega/json.h>
#include <mega/megaapp.h>
#include <mega/megaclient.h>
#include <mega/node.h>
#include <mega/setandelement.h>
#include <mega/types.h>
#include <mega/utils.h>

#include <map>
#include <memory>
#include <string>

using namespace mega;

namespace
{

// deterministic, non-repeating byte pattern
std::string makeBytes(size_t count, byte seed)
{
    std::string s(count, '\0');
    for (size_t i = 0; i < count; ++i)
    {
        s[i] = static_cast<char>(seed + static_cast<byte>(i * 7));
    }
    return s;
}

// AES-CBC (no padding) with a 16 or 32 byte key, exactly as the SDK does it
// through SymmCipher::setkey(const std::string*)
std::string cbcEncrypt(const std::string& key, const std::string& plain)
{
    SymmCipher cipher;
    EXPECT_TRUE(cipher.setkey(&key)) << "test bug: key length " << key.size();
    EXPECT_EQ(plain.size() % SymmCipher::BLOCKSIZE, 0u) << "test bug: plaintext not block aligned";

    std::string out(plain);
    EXPECT_TRUE(cipher.cbc_encrypt(reinterpret_cast<byte*>(&out[0]), out.size()));
    return out;
}

std::string padToBlock(std::string s)
{
    const size_t rem = s.size() % SymmCipher::BLOCKSIZE;
    if (rem)
    {
        s.append(SymmCipher::BLOCKSIZE - rem, '\0');
    }
    return s;
}

class SetsAndElementsDecryptTest: public ::testing::Test
{
protected:
    static constexpr const char* kFileName = "photo.jpg";

    MegaApp mApp;
    std::shared_ptr<MegaClient> mClient;

    std::string mMasterKey;
    std::string mSetKey;

    const handle mSetId = 0x1122334455667788ull;
    const handle mElementId = 0x8877665544332211ull;
    const handle mElementId2 = 0x8877665544332222ull;
    const handle mNodeHandle = 0x0000AABBCCDDEEFFull; // 6 significant bytes
    const handle mNodeHandle2 = 0x0000AABBCCDDEE00ull;
    const handle mUserHandle = 0x0102030405060708ull;

    void SetUp() override
    {
        mClient = mt::makeClient(mApp);

        mMasterKey = makeBytes(SymmCipher::KEYLENGTH, 0x40);
        mClient->key.setkey(reinterpret_cast<const byte*>(mMasterKey.data()));

        mSetKey = makeBytes(SETNODEKEYLENGTH, 0x80);
    }

    // --- JSON builders -------------------------------------------------

    std::string setJson(const std::string& encSetKey,
                        const std::string& encSetAttrs = std::string()) const
    {
        std::string j = "{\"id\":\"" + toHandle(mSetId) + "\",\"k\":\"" + Base64::btoa(encSetKey) +
                        "\",\"ts\":1";
        if (!encSetAttrs.empty())
        {
            j += ",\"at\":\"" + Base64::btoa(encSetAttrs) + "\"";
        }
        j += "}";
        return j;
    }

    std::string elementJson(handle elementId,
                            handle nodeHandle,
                            const std::string& encElementKey,
                            const std::string& encElementAttrs = std::string()) const
    {
        std::string j = "{\"id\":\"" + toHandle(elementId) + "\",\"s\":\"" + toHandle(mSetId) +
                        "\",\"h\":\"" + toNodeHandle(nodeHandle) + "\",\"k\":\"" +
                        Base64::btoa(encElementKey) + "\",\"ts\":1";
        if (!encElementAttrs.empty())
        {
            j += ",\"at\":\"" + Base64::btoa(encElementAttrs) + "\"";
        }
        j += "}";
        return j;
    }

    std::string nodeJson(handle nodeHandle, const std::string& b64NodeAttrs) const
    {
        return "{\"h\":\"" + toNodeHandle(nodeHandle) + "\",\"u\":\"" + toHandle(mUserHandle) +
               "\",\"s\":1234,\"at\":\"" + b64NodeAttrs + "\",\"ts\":1}";
    }

    // "aft" shape: Set, Elements and the referenced nodes' metadata
    static std::string payload(const std::string& set,
                               const std::string& elements,
                               const std::string& nodes)
    {
        return "{\"s\":[" + set + "],\"e\":[" + elements + "],\"n\":[" + nodes + "]}";
    }

    // "aesp" (fetchnodes) shape: no "n" array, the nodes are in the user's own tree
    static std::string payloadWithoutNodes(const std::string& set, const std::string& elements)
    {
        return "{\"s\":[" + set + "],\"e\":[" + elements + "]}";
    }

    // --- crypto helpers ------------------------------------------------

    std::string encryptSetKey(const std::string& setKeyPlain) const
    {
        return cbcEncrypt(mMasterKey, setKeyPlain);
    }

    std::string encryptElementKey(const std::string& elementKeyPlain) const
    {
        return cbcEncrypt(mSetKey, elementKeyPlain);
    }

    // node attributes as the owner would have produced them: "MEGA{...}" padded and
    // encrypted with the node key (== Element key), then B64 encoded
    static std::string validNodeAttrs(const std::string& nodeKey)
    {
        std::string plain = std::string("MEGA{\"c\":\"fingerprint\",\"n\":\"") + kFileName + "\"}";
        return Base64::btoa(cbcEncrypt(nodeKey, padToBlock(std::move(plain))));
    }

    // block aligned garbage: enough to reach the cipher, never a valid attribute string
    static std::string garbageNodeAttrs()
    {
        return Base64::btoa(makeBytes(SymmCipher::BLOCKSIZE, 0x11));
    }

    // --- driver --------------------------------------------------------

    error parse(const std::string& json,
                std::map<handle, Set>& sets,
                std::map<handle, elementsmap_t>& elements)
    {
        JSON j;
        j.pos = json.c_str();
        if (!j.enterobject())
        {
            ADD_FAILURE() << "test bug: payload is not a JSON object";
            return API_EINTERNAL;
        }
        return mClient->readSetsAndElements(j, sets, elements);
    }

    static size_t countElements(const std::map<handle, elementsmap_t>& elements, handle setId)
    {
        auto it = elements.find(setId);
        return it == elements.end() ? 0u : it->second.size();
    }
};

} // namespace

// Direct reproduction of the reported crash site: Node::decryptattr must not
// dereference a null cipher.
TEST(NodeDecryptAttr, NullCipherReturnsNull)
{
    const std::string b64 = Base64::btoa(makeBytes(SymmCipher::BLOCKSIZE, 0x33));

    std::unique_ptr<byte[]> buf(Node::decryptattr(nullptr, b64.c_str(), b64.size()));
    EXPECT_EQ(buf, nullptr);

    // and the trivial inputs keep behaving as before
    SymmCipher cipher;
    EXPECT_EQ(Node::decryptattr(&cipher, b64.c_str(), 0), nullptr);
    EXPECT_EQ(Node::decryptattr(nullptr, b64.c_str(), 0), nullptr);
}

// --- baseline ------------------------------------------------------------

TEST_F(SetsAndElementsDecryptTest, ElementKey32Bytes_HappyPath)
{
    const std::string nodeKey = makeBytes(FILENODEKEYLENGTH, 0xA0);

    std::map<handle, Set> sets;
    std::map<handle, elementsmap_t> elements;
    ASSERT_EQ(parse(payload(setJson(encryptSetKey(mSetKey)),
                            elementJson(mElementId, mNodeHandle, encryptElementKey(nodeKey)),
                            nodeJson(mNodeHandle, validNodeAttrs(nodeKey))),
                    sets,
                    elements),
              API_OK);

    ASSERT_EQ(sets.size(), 1u);
    EXPECT_EQ(sets.begin()->second.key(), mSetKey);

    ASSERT_EQ(countElements(elements, mSetId), 1u);
    const SetElement& el = elements[mSetId][mElementId];
    EXPECT_EQ(el.key(), nodeKey);
    ASSERT_NE(el.nodeMetadata(), nullptr);
    EXPECT_EQ(el.nodeMetadata()->filename, kFileName);
    EXPECT_EQ(el.nodeMetadata()->fingerprint, "fingerprint");
    EXPECT_EQ(el.nodeMetadata()->h, mNodeHandle);
}

TEST_F(SetsAndElementsDecryptTest, ElementKey16Bytes_Accepted)
{
    // not produced by current clients, but a valid SymmCipher key length: must not be rejected
    const std::string nodeKey = makeBytes(FOLDERNODEKEYLENGTH, 0xA0);

    std::map<handle, Set> sets;
    std::map<handle, elementsmap_t> elements;
    ASSERT_EQ(parse(payload(setJson(encryptSetKey(mSetKey)),
                            elementJson(mElementId, mNodeHandle, encryptElementKey(nodeKey)),
                            nodeJson(mNodeHandle, validNodeAttrs(nodeKey))),
                    sets,
                    elements),
              API_OK);

    ASSERT_EQ(sets.size(), 1u);
    ASSERT_EQ(countElements(elements, mSetId), 1u);
    const SetElement& el = elements[mSetId][mElementId];
    EXPECT_EQ(el.key(), nodeKey);
    ASSERT_NE(el.nodeMetadata(), nullptr);
    EXPECT_EQ(el.nodeMetadata()->filename, kFileName);
}

// --- malicious / malformed Element key ----------------------------------

// 48 bytes: block aligned, so it sails through CBC decryption, but SymmCipher
// rejects it. Element without its own attrs, node attrs non-empty: this is
// exactly the combination that used to crash the recipient.
TEST_F(SetsAndElementsDecryptTest, ElementKey48Bytes_ElementDropped_NoCrash)
{
    const std::string badKey = makeBytes(3 * SymmCipher::BLOCKSIZE, 0xA0);

    std::map<handle, Set> sets;
    std::map<handle, elementsmap_t> elements;
    ASSERT_EQ(parse(payload(setJson(encryptSetKey(mSetKey)),
                            elementJson(mElementId, mNodeHandle, encryptElementKey(badKey)),
                            nodeJson(mNodeHandle, garbageNodeAttrs())),
                    sets,
                    elements),
              API_OK);

    ASSERT_EQ(sets.size(), 1u);
    EXPECT_EQ(countElements(elements, mSetId), 0u);
}

// 1 byte: not even block aligned; must be rejected before reaching AES-CBC.
TEST_F(SetsAndElementsDecryptTest, ElementKey1Byte_ElementDropped_NoCrash)
{
    std::map<handle, Set> sets;
    std::map<handle, elementsmap_t> elements;
    ASSERT_EQ(parse(payload(setJson(encryptSetKey(mSetKey)),
                            elementJson(mElementId, mNodeHandle, std::string(1, 'x')),
                            nodeJson(mNodeHandle, garbageNodeAttrs())),
                    sets,
                    elements),
              API_OK);

    ASSERT_EQ(sets.size(), 1u);
    EXPECT_EQ(countElements(elements, mSetId), 0u);
}

// Same bad key, but the Element also carries attributes: both the new key-length
// check and the pre-existing attribute decryption path must agree on dropping it.
TEST_F(SetsAndElementsDecryptTest, ElementWithBadKeyAndAttrs_ElementDropped)
{
    const std::string badKey = makeBytes(3 * SymmCipher::BLOCKSIZE, 0xA0);
    const std::string someAttrs = makeBytes(2 * SymmCipher::BLOCKSIZE, 0x55);

    std::map<handle, Set> sets;
    std::map<handle, elementsmap_t> elements;
    ASSERT_EQ(
        parse(payload(setJson(encryptSetKey(mSetKey)),
                      elementJson(mElementId, mNodeHandle, encryptElementKey(badKey), someAttrs),
                      nodeJson(mNodeHandle, garbageNodeAttrs())),
              sets,
              elements),
        API_OK);

    ASSERT_EQ(sets.size(), 1u);
    EXPECT_EQ(countElements(elements, mSetId), 0u);
}

// Dropping is per Element: a valid sibling survives.
TEST_F(SetsAndElementsDecryptTest, MixedElements_OnlyBadOneDropped)
{
    const std::string goodKey = makeBytes(FILENODEKEYLENGTH, 0xA0);
    const std::string badKey = makeBytes(3 * SymmCipher::BLOCKSIZE, 0xB0);

    const std::string elements2 = elementJson(mElementId, mNodeHandle, encryptElementKey(goodKey)) +
                                  "," +
                                  elementJson(mElementId2, mNodeHandle2, encryptElementKey(badKey));
    const std::string nodes2 = nodeJson(mNodeHandle, validNodeAttrs(goodKey)) + "," +
                               nodeJson(mNodeHandle2, garbageNodeAttrs());

    std::map<handle, Set> sets;
    std::map<handle, elementsmap_t> elements;
    ASSERT_EQ(parse(payload(setJson(encryptSetKey(mSetKey)), elements2, nodes2), sets, elements),
              API_OK);

    ASSERT_EQ(sets.size(), 1u);
    ASSERT_EQ(countElements(elements, mSetId), 1u);
    ASSERT_EQ(elements[mSetId].count(mElementId), 1u);
    EXPECT_EQ(elements[mSetId].count(mElementId2), 0u);
    ASSERT_NE(elements[mSetId][mElementId].nodeMetadata(), nullptr);
    EXPECT_EQ(elements[mSetId][mElementId].nodeMetadata()->filename, kFileName);
}

// --- "aesp" (fetchnodes) shape: no "n" array ----------------------------

// Without node metadata the Element is kept on its own merits: a valid key keeps
// it (with no nodeMetadata attached), an invalid key still drops it.
TEST_F(SetsAndElementsDecryptTest, NoNodeArray_BadElementDropped_GoodElementKept)
{
    const std::string goodKey = makeBytes(FILENODEKEYLENGTH, 0xA0);
    const std::string badKey = makeBytes(3 * SymmCipher::BLOCKSIZE, 0xB0);

    const std::string elements2 = elementJson(mElementId, mNodeHandle, encryptElementKey(goodKey)) +
                                  "," +
                                  elementJson(mElementId2, mNodeHandle2, encryptElementKey(badKey));

    std::map<handle, Set> sets;
    std::map<handle, elementsmap_t> elements;
    ASSERT_EQ(
        parse(payloadWithoutNodes(setJson(encryptSetKey(mSetKey)), elements2), sets, elements),
        API_OK);

    ASSERT_EQ(sets.size(), 1u);
    EXPECT_EQ(sets.begin()->second.key(), mSetKey);

    ASSERT_EQ(countElements(elements, mSetId), 1u);
    ASSERT_EQ(elements[mSetId].count(mElementId), 1u);
    EXPECT_EQ(elements[mSetId].count(mElementId2), 0u);
    EXPECT_EQ(elements[mSetId][mElementId].key(), goodKey);
    EXPECT_EQ(elements[mSetId][mElementId].nodeMetadata(), nullptr);
}

TEST_F(SetsAndElementsDecryptTest, NoNodeArray_ElementKey1Byte_ElementDropped)
{
    std::map<handle, Set> sets;
    std::map<handle, elementsmap_t> elements;
    ASSERT_EQ(parse(payloadWithoutNodes(setJson(encryptSetKey(mSetKey)),
                                        elementJson(mElementId, mNodeHandle, std::string(1, 'x'))),
                    sets,
                    elements),
              API_OK);

    ASSERT_EQ(sets.size(), 1u);
    EXPECT_EQ(countElements(elements, mSetId), 0u);
}

// --- malformed Set key --------------------------------------------------

// A Set key that decrypts to the wrong length must take the whole Set (and its
// Elements) down, with or without Set attributes.
TEST_F(SetsAndElementsDecryptTest, BadSetKey_WithAttrs_SetDropped)
{
    const std::string badSetKey = makeBytes(3 * SymmCipher::BLOCKSIZE, 0x80);
    const std::string someAttrs = makeBytes(2 * SymmCipher::BLOCKSIZE, 0x55);
    const std::string nodeKey = makeBytes(FILENODEKEYLENGTH, 0xA0);

    std::map<handle, Set> sets;
    std::map<handle, elementsmap_t> elements;
    ASSERT_EQ(parse(payload(setJson(encryptSetKey(badSetKey), someAttrs),
                            elementJson(mElementId, mNodeHandle, cbcEncrypt(mSetKey, nodeKey)),
                            nodeJson(mNodeHandle, validNodeAttrs(nodeKey))),
                    sets,
                    elements),
              API_OK);

    EXPECT_TRUE(sets.empty());
    EXPECT_EQ(countElements(elements, mSetId), 0u);
}

TEST_F(SetsAndElementsDecryptTest, BadSetKey_NoAttrs_SetDropped)
{
    const std::string badSetKey = makeBytes(3 * SymmCipher::BLOCKSIZE, 0x80);
    const std::string nodeKey = makeBytes(FILENODEKEYLENGTH, 0xA0);

    std::map<handle, Set> sets;
    std::map<handle, elementsmap_t> elements;
    ASSERT_EQ(parse(payload(setJson(encryptSetKey(badSetKey)),
                            elementJson(mElementId, mNodeHandle, cbcEncrypt(mSetKey, nodeKey)),
                            nodeJson(mNodeHandle, validNodeAttrs(nodeKey))),
                    sets,
                    elements),
              API_OK);

    EXPECT_TRUE(sets.empty());
    EXPECT_EQ(countElements(elements, mSetId), 0u);
}

TEST_F(SetsAndElementsDecryptTest, SetKey1Byte_SetDropped)
{
    const std::string nodeKey = makeBytes(FILENODEKEYLENGTH, 0xA0);

    std::map<handle, Set> sets;
    std::map<handle, elementsmap_t> elements;
    ASSERT_EQ(parse(payload(setJson(std::string(1, 'x')),
                            elementJson(mElementId, mNodeHandle, cbcEncrypt(mSetKey, nodeKey)),
                            nodeJson(mNodeHandle, validNodeAttrs(nodeKey))),
                    sets,
                    elements),
              API_OK);

    EXPECT_TRUE(sets.empty());
    EXPECT_EQ(countElements(elements, mSetId), 0u);
}
