/**
 * @file mega/utils.h
 * @brief Mega SDK various utilities and helper classes
 *
 * (c) 2013-2014 by Mega Limited, Auckland, New Zealand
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

#ifndef MEGA_UTILS_H
#define MEGA_UTILS_H 1
#include "overloaded.h"
#include "types.h"

#include <algorithm>
#include <charconv>
#include <condition_variable>
#include <mutex>
#include <shared_mutex>
#include <thread>
#include <type_traits>
#undef SSIZE_MAX
#include <utf8proc/utf8proc.h>
#undef SSIZE_MAX

// Include ICU headers
#include <unicode/uchar.h>

namespace mega {
std::string toNodeHandle(handle nodeHandle);
std::string toNodeHandle(NodeHandle nodeHandle);
NodeHandle toNodeHandle(const byte* data);  // consider moving functionality to NodeHandle
NodeHandle toNodeHandle(const std::string* data);
std::string toHandle(handle h);
handle stringToHandle(const std::string& b64String, const int handleSize);
std::pair<bool, TypeOfLink> toTypeOfLink (nodetype_t type);
#define LOG_NODEHANDLE(x) toNodeHandle(x)
#define LOG_HANDLE(x) toHandle(x)
class SimpleLogger;
class LocalPath;
SimpleLogger& operator<<(SimpleLogger&, NodeHandle h);
SimpleLogger& operator<<(SimpleLogger&, UploadHandle h);
SimpleLogger& operator<<(SimpleLogger&, NodeOrUploadHandle h);
SimpleLogger& operator<<(SimpleLogger& s, const LocalPath& lp);

typedef enum
{
    FORMAT_SCHEDULED_COPY = 0,  // 20221205123045
    FORMAT_ISO8601        = 1,  // 20221205T123045
} date_time_format_t;

typedef enum
{
    NODE_COMP_EREAD = -21,
    NODE_COMP_CANCELLED = -3,
    NODE_COMP_EARGS = -2,
    NODE_COMP_PENDING = -1,
    NODE_COMP_EQUAL = 0,
    NODE_COMP_DIFFERS_FP = 1,
    NODE_COMP_DIFFERS_MAC = 2,
    NODE_COMP_DIFFERS_MTIME = 3,
} node_comparison_result;

std::string nodeComparisonResultToStr(const node_comparison_result result);

std::string backupTypeToStr(BackupType type);

struct MEGA_API ChunkedHash
{
    static const int SEGSIZE = 131072;

    static m_off_t chunkfloor(m_off_t);
    static m_off_t chunkceil(m_off_t, m_off_t limit = -1);
};

/**
 * @brief Padded encryption using AES-128 in CBC mode.
 */
struct MEGA_API PaddedCBC
{
    /**
     * @brief Encrypts a string after padding it to block length.
     *
     * Note: With an IV, only use the first 8 bytes.
     *
     * @param data Data buffer to be encrypted. Encryption is done in-place,
     *     so cipher text will be in `data` afterwards as well.
     * @param key AES key for encryption.
     * @param iv Optional initialisation vector for encryption. Will use a
     *     zero IV if not given. If `iv` is a zero length string, a new IV
     *     for encryption will be generated and available through the reference.
     * @return true if encryption was successful.
     */
    static bool encrypt(PrnGen &rng, string* data, SymmCipher* key, string* iv = NULL);

    /**
     * @brief Decrypts a string and strips the padding.
     *
     * Note: With an IV, only use the first 8 bytes.
     *
     * @param data Data buffer to be decrypted. Decryption is done in-place,
     *     so plain text will be in `data` afterwards as well.
     * @param key AES key for decryption.
     * @param iv Optional initialisation vector for encryption. Will use a
     *     zero IV if not given.
     * @return true if decryption was successful.
     */
    static bool decrypt(string* data, SymmCipher* key, string* iv = NULL);
};

class MEGA_API HashSignature
{
    Hash* hash;

public:
    // add data
    void add(const byte*, unsigned);

    // generate signature
    unsigned get(AsymmCipher*, byte*, unsigned);

    // verify signature
    bool checksignature(AsymmCipher*, const byte*, unsigned);

    HashSignature(Hash*);
    ~HashSignature();
};

/**
 * @brief Crypto functions related to payments
 */
class MEGA_API PayCrypter
{
    /**
     * @brief Length of the AES key
     */
    static const int ENC_KEY_BYTES = 16;

    /**
     * @brief Lenght of the key to generate the HMAC
     */
    static const int MAC_KEY_BYTES = 32;

    /**
     * @brief Length of the IV for AES-CBC
     */
    static const int IV_BYTES = 16;

    /**
     * @brief Buffer for the AES key and the HMAC key
     */
    byte keys[ENC_KEY_BYTES+MAC_KEY_BYTES];

    /**
     * @brief Pointer to the buffer with the AES key
     */
    byte *encKey;

    /**
     * @brief Pointer to the buffer with the HMAC key
     */
    byte *hmacKey;

    /**
     * @brief Buffer with the IV for AES-CBC
     */
    byte iv[IV_BYTES];

    /**
     * @brief Random blocks generator
     */
    PrnGen &rng;

public:

    /**
     * @brief Constructor. Initializes keys with random values.
     */
    PayCrypter(PrnGen &rng);

    /**
     * @brief Updates the crypto keys (mainly for testing)
     * @param newEncKey New AES key (must contain ENC_KEY_BYTES bytes)
     * @param newHmacKey New HMAC key (must contain MAC_KEY_BYTES bytes)
     * @param newIv New IV for AES-CBC (must contain IV_BYTES bytes)
     */
    void setKeys(const byte *newEncKey, const byte *newHmacKey, const byte *newIv);

    /**
     * @brief Encrypts the cleartext and returns the payload string.
     *
     * The clear text is encrypted with AES-CBC, then a HMAC-SHA256 is generated for (IV + ciphertext)
     * and finally returns (HMAC + IV + ciphertext)
     *
     * @param cleartext Clear text to generate the payload
     * @param result The function will fill this string with the generated payload
     * @return True if the funcion succeeds, otherwise false
     */
    bool encryptPayload(const string *cleartext, string *result);

    /**
     * @brief Encrypts the cleartext using RSA with random padding.
     *
     * A 2-byte header is inserted just before the clear text with the size in bytes.
     * The result is padded with random bytes. Then RSA is applied and the result is returned
     * in the third parameter, with a 2-byte header that contains the size of the result of RSA.
     *
     * @param cleartext Clear text to encrypt with RSA
     * @param pubkdata Public key in binary format (result of AsymmCipher::serializekey)
     * @param pubkdatalen Size (in bytes) of pubkdata
     * @param result RSA encrypted text, with a 2-byte header with the size of the RSA buffer in bytes
     * @param randompadding Enables padding with random bytes. Otherwise, the cleartext is 0-padded
     * @return True if the funcion succeeds, otherwise false
     */
    bool rsaEncryptKeys(const string *cleartext, const byte *pubkdata, int pubkdatalen, string *result, bool randompadding = true);

    /**
     * @brief Encrypts clear text data to an authenticated ciphertext, authenticated with an HMAC.
     * @param cleartext Clear text as byte string
     * @param pubkdata Public key in binary format (result of AsymmCipher::serializekey)
     * @param pubkdatalen Size (in bytes) of pubkdata
     * @param result Encrypted data block as byte string.
     * @param randompadding Enables padding with random bytes. Otherwise, the cleartext is 0-padded
     * @return True if the funcion succeeds, otherwise false
     */
    bool hybridEncrypt(const string *cleartext, const byte *pubkdata, int pubkdatalen, string *result, bool randompadding = true);
};

// read/write multibyte words
struct MEGA_API MemAccess
{
#ifndef ALLOW_UNALIGNED_MEMORY_ACCESS
    template<typename T> static T get(const char* ptr)
    {
        T val;
        memcpy(&val,ptr,sizeof(T));
        return val;
    }

    template<typename T> static void set(byte* ptr, T val)
    {
        memcpy(ptr,&val,sizeof val);
    }
#else
    template<typename T> static T get(const char* ptr)
    {
        return *(T*)ptr;
    }

    template<typename T> static void set(byte* ptr, T val)
    {
        *(T*)ptr = val;
    }
#endif
};

#ifdef _WIN32
// get the Windows error message in UTF-8
std::string winErrorMessage(DWORD error);

#endif

class Utils {
public:
    /**
     * @brief Converts a character string from UTF-8 to Unicode
     * This method is a workaround for a legacy bug where Webclient used to encode
     * each byte of the array in UTF-8, resulting in a wider string of variable length.
     * @note The UTF-8 string should only contain characters encoded as 1 or 2 bytes.
     * @param src Characters string encoded in UTF-8
     * @param srclen Length of the string (in bytes)
     * @param result String holding the byte array of Unicode characters
     * @return True if success, false if the byte 'src' is not a valid UTF-8 string
     */
    static bool utf8toUnicode(const uint8_t *src, unsigned srclen, string *result);

    /**
     * @brief Determines size in bytes of a valid UTF-8 sequence.
     * @param c first character of UTF-8 sequence
     * @return the size of UTF-8 sequence if its valid, otherwise returns 0
     */
    static size_t utf8SequenceSize(unsigned char c);

    /**
     * @brief This function is analogous to a32_to_str in js version.
     * Converts a vector of <T> elements into a std::string
     *
     * @param data a vector of <T> elements
     * @note this function has been initially designed to work with <T> = uint32_t or <T> = int32_t
     * This is a valid example: <t> = uint32_t, data = [1952805748] => return_value = "test"
     *
     * @return returns a std::string
     */
    template<typename T> static std::string a32_to_str(std::vector<T> data)
    {
        size_t size = data.size() * sizeof(T);
        std::unique_ptr<char[]> result(new char[size]);
        for (size_t i = 0; i < size; ++i)
        {
            result[i] = static_cast<char>((data[i >> 2] >> (24 - (i & 3) * 8)) & 255);
        }
        return std::string (result.get(), size);
    }

    /**
     * @brief This function is analogous to str_to_a32 in js version.
     * Converts a std::string into a vector of <T> elements
     *
     * @param data a std::string
     * @note this function has been initially designed to work with <T> = uint32_t or <T> = int32_t
     * This is a valid example: <t> = uint32_t, data = "test"  => return_value = [1952805748]
     *
     * @return returns a vector of <T> elements
     */
    template<typename T> static std::vector<T> str_to_a32(std::string data)
    {
        std::vector<T> data32((data.size() + 3) >> 2);
        for (size_t i = 0; i < data.size(); ++i)
        {
            data32[i >> 2] |= (data[i] & 255) << (24 - (i & 3) * 8);
        }
        return data32;
    }

    static std::string stringToHex(const std::string& input, bool spaceBetweenBytes = false);
    static std::string hexToString(const std::string& input);
    /**
     * @brief Converts a hexadecimal string to a uint64_t value. The input string may or may not have the hex prefix "0x".
     *
     * @param input The hexadecimal string to be converted (ex: "78b1bbbda5f32526", "0x10FF, "0x0001")
     * @return The uint64_t value corresponding to the input hexadecimal string.
    */
    static uint64_t hexStringToUint64(const std::string &input);
    /**
     * @brief Converts a 8-byte numeric value to a 16-character lowercase hexadecimal string, with zero-padding if necessary.
     *
     * @param input The uint64_t value to be converted to a hexadecimal string.
     * @return A 16-character lowercase hexadecimal string representation of the input value (ex: "78b1bbbda5f32526").
     *
    */
    static std::string uint64ToHexString(uint64_t input);

    static int32_t toLower(const int32_t c)
    {
        return utf8proc_tolower(c);
    }

    static int32_t toUpper(const int32_t c)
    {
        return utf8proc_toupper(c);
    }

    static string toUpperUtf8(const string& text);
    static string toLowerUtf8(const string& text);

    // Platform-independent case-insensitive comparison.
    static int icasecmp(const std::string& lhs, const std::string& rhs);
    static int icasecmp(const char* lhs, const char* rhs);

    static int icasecmp(const std::wstring& lhs, const std::wstring& rhs);
    static int icasecmp(const wchar_t* lhs, const wchar_t* rhs);

    static int icasecmp(const std::string& lhs,
                        const std::string& rhs,
                        const size_t length);

    static int icasecmp(const std::wstring& lhs,
                        const std::wstring& rhs,
                        const size_t length);

    // Same as above but only case-insensitive on Windows.
    static int pcasecmp(const std::string& lhs,
                        const std::string& rhs,
                        const size_t length);

    static int pcasecmp(const std::wstring& lhs,
                        const std::wstring& rhs,
                        const size_t length);

    static std::string replace(const std::string& str,
                               char search,
                               char replace);
    static std::string replace(const std::string& str,
                               const std::string& search,
                               const std::string& replacement);

    // join({"a", "new", "loom"}, "; ") -> "a; new; loom"
    static std::string join(const std::vector<std::string>& items, const std::string& with);
    template<typename T>
    static bool startswith(const std::basic_string<T>& str, const std::basic_string<T>& start);

    template<typename T>
    static bool startswith(const std::basic_string<T>& str, T chr)
    {
        return str.length() >= 1 && chr == str.front();
    }

    template<typename T>
    static const T* startswith(const T* str, const T* start);

    template<typename T>
    static const T* startswith(const std::basic_string<T>& str, const T* start)
    {
        return startswith(str.c_str(), start);
    }

    template<typename T>
    static bool endswith(const T* str, size_t strLen, const T* suffix, size_t suffixLen);
    static bool endswith(const std::string& str, char chr);
    static const std::string _trimDefaultChars;
    // return string with trimchrs removed from front and back of given string str
    static string trim(const string& str, const string& trimchars = _trimDefaultChars);


    // --- environment functions that work with Unicode UTF-8 on Windows (set/unset/get) ---

    static bool hasenv(const std::string& key);
    static std::pair<std::string, bool> getenv(const std::string& key);
    // return def if value not found
    static std::string getenv(const std::string& key, const std::string& def);
    static void setenv(const std::string& key, const std::string& value);
    static void unsetenv(const std::string& key);

    static std::string getIcuVersion();
};

extern m_time_t m_time(m_time_t* tt = NULL);
extern struct tm* m_localtime(m_time_t, struct tm *dt);
extern struct tm* m_gmtime(m_time_t, struct tm *dt);
extern m_time_t m_mktime(struct tm*);
extern dstime m_clock_getmonotonictimeDS();
// Similar behaviour to mktime but it receives a struct tm with a date in UTC and return mktime in UTC
extern m_time_t m_mktime_UTC(const struct tm *src);

/**
 * Converts a datetime from string format into a Unix timestamp
 * Allowed input formats:
 *  + FORMAT_SCHEDULED_COPY  => 20221205123045   => output format: Unix timestamp in deciseconds
 *  + FORMAT_ISO8601         => 20221205T123045  => output format: Unix timestamp in seconds
 */
extern time_t stringToTimestamp(string stime, date_time_format_t format);

/**
 * @brief Returns true if y is a leap year in the Gregorian calendar
 */
bool isLeapYear(int y);

/**
 * @brief Returns the number of days in month mo (1-12) of year y, or 0 if mo is out of range
 */
int daysInMonth(int y, int mo);

/**
 * @brief Checks that a date in YYYYMMDD form is a real calendar date
 *
 * Only the format is checked (year 1970-9999, month 1-12, day valid for that month,
 * leap years included), not whether the date is in the past or future.
 *
 * @param date Date as an integer, e.g. 20261019
 * @return true if the date is valid, e.g. 20240229; false for 20230229, 20261399 or 123
 */
bool isValidYyyymmdd(int date);

std::string rfc1123_datetime(time_t time);

/**
 * @brief Percent encodes a value for use in a URL, byte by byte.
 *
 * Every byte outside the ASCII letters, the ASCII digits and the characters - _ . ~ / :
 * is percent encoded, so a multibyte UTF-8 sequence becomes one escape per byte. The set
 * is pure ASCII, so it does not change with the locale or with the sign of char.
 *
 * The characters / and : are kept as they are. This escapes a whole URL and not a single
 * path segment.
 */
std::string webdavurlescape(const std::string& value);

/**
 * @brief Escapes one byte of a node name for the WebDAV PROPFIND response and for the HTTP
 * directory listing.
 *
 * The result must be valid both in XML without a DTD and in HTML. Only the five XML
 * predefined entities, which are \&amp; \&lt; \&gt; \&quot; and \&apos;, and numeric
 * character references may ever be emitted. Do not add a named reference like \&percnt;
 * or the invalid \&add;. XML does not predefine them, so a client drops the whole PROPFIND
 * response and not only the name that carries them.
 *
 * XML cannot hold a C0 control other than tab, LF and CR in any form. Such a byte is
 * replaced by U+FFFD instead of being escaped. This is the only case where the escaped name
 * no longer means the original byte. The href from webdavurlescape() still keeps it.
 *
 * A byte that needs no escaping is returned as it is. This includes every byte of a
 * multibyte UTF-8 sequence, so the output does not depend on the sign of char.
 */
std::string escapewebdavchar(const char c);

/**
 * @brief Applies escapewebdavchar() to every byte of a node name.
 */
std::string webdavnameescape(const std::string& value);

/**
 * @brief Selects which control bytes sanitizeFtpResponseText() escapes.
 *
 * Both values escape the ASCII control bytes, that is 0x00-0x1F and 0x7F, and
 * leave every other byte alone, UTF-8 included. They differ in one byte only,
 * the tab.
 */
enum class FtpTextEscaping
{
    /**
     * Escape every control byte except the tab, so the text stays usable as an
     * argument of a later command. Use it for text the client is expected to
     * send back, that is a name in a listing, either form of it, and the PWD
     * path. A graphical client takes the name out of the LIST line it parses,
     * while a scripted one takes it from NLST, so both forms are sent back.
     *
     * The tab is kept because it reaches the server intact inside a command
     * argument and real names do carry one, so escaping it would break a name
     * that used to be reachable. The other control bytes are a different case.
     * CR, LF and NUL cannot travel in an argument at all, and the rest are never
     * in a real name, while a client listing a directory prints these entries
     * straight to its terminal, where an escape sequence in a name would drive
     * that terminal. A name holding one stops being reachable through the
     * listing, and that is the price of not handing it over.
     */
    ReusableAsArgument,

    /**
     * Escape every control byte, the tab included. The result is display only,
     * see the note below. Use it for text no client is expected to send back,
     * such as a reply message or the text of an error.
     */
    DisplayOnly,
};

/**
 * @brief Sanitizes text for inclusion in an FTP response.
 *
 * Escapes control bytes as percent-encoded uppercase hexadecimal values, for
 * example 0x1B becomes "%1B". Which bytes are escaped is selected by the policy.
 * All other bytes, including printable ASCII and UTF-8 bytes, are left
 * unchanged.
 *
 * There is no decoder on the input side. A command argument is matched against
 * node names byte for byte, so text escaped with DisplayOnly is for display
 * only and must not be emitted where the client is expected to send the value
 * back.
 *
 * The transform is deliberately not reversible. A percent sign is left as is, so
 * a name that literally spells out an escape sequence renders exactly like the
 * escaped form of the byte that sequence names. Escaping the percent sign would
 * disfigure the common case in display text, and under ReusableAsArgument it
 * would break the very reuse that policy exists for.
 *
 * The hexadecimal digits are uppercase on purpose. Do not lowercase them to match
 * the escaping of names a local filesystem cannot hold, which looks similar but
 * has a decoder, and that decoder runs on the way back from a local file name to
 * a node name. It only accepts a lowercase low nibble, so an escape written here
 * stays text if a listed name is ever saved to disk and uploaded again, instead
 * of turning back into the byte it stands for. That covers the escapes whose low
 * nibble is a letter, CR and LF among them. The ones ending in a digit, such as
 * NUL and TAB, do decode back on that trip whatever case is used.
 *
 * @param value Text to sanitize.
 * @param policy Which control bytes to escape.
 * @return Sanitized text that cannot inject FTP response line delimiters.
 */
std::string sanitizeFtpResponseText(const std::string_view value, const FtpTextEscaping policy);

/**
 * @brief Formats a pathname for an FTP reply that carries one, that is a 257 reply.
 *
 * Wraps the pathname in double quotes and doubles every double quote inside it,
 * as required by RFC 959 Appendix II. Without the doubling a name holding a
 * double quote closes the quoted string early, so a client parsing the reply
 * ends up with a truncated pathname and loses track of where it is.
 *
 * Unlike percent-escaping, this is understood by the client, which undoes the
 * doubling and recovers the pathname byte for byte.
 *
 * @param path Pathname to format, already sanitized for the response.
 * @return The pathname wrapped in double quotes, embedded ones doubled.
 */
std::string quoteFtpResponsePathname(const std::string_view path);

/**
 * @brief Tells whether text is a single, properly terminated FTP reply line.
 *
 * True when the text ends with the line delimiter and holds no CR or LF before
 * it. The control channel frames one reply per line, so any earlier CR or LF
 * splits one reply into several, which is what a name reflected into a reply
 * must never be able to do. A lone LF counts, since most clients break lines on
 * it alone.
 *
 * A reply that is multi-line by design, and FEAT is the only one, does not
 * satisfy this and has to be excluded by the caller.
 *
 * @param response Reply text, delimiter included.
 * @param delimiter Line delimiter the server appends, that is CRLF.
 * @return True if the text holds exactly one terminated line.
 */
bool isSingleLineFtpResponse(const std::string_view response, const std::string_view delimiter);

void tolower_string(std::string& str);

#ifdef __APPLE__
int macOSmajorVersion();
#endif

// file chunk macs
class chunkmac_map
{

    struct ChunkMAC
    {
        // do not change the size or layout, it is directly serialized to db from whatever the binary format is for this compiler/platform
        byte mac[SymmCipher::BLOCKSIZE];

        // For a partially completed chunk, offset is the number of bytes processed (from the start of the chunk)
        // For a finished chunk, it's 0
        // When we start consolidating from the front for macsmac calculation, it's -1 (and finished==true)
        unsigned int offset = 0;

        // True when the entire chunk has been processed.
        // For the special case of the first record being the macsmac calculation to this point,
        // finished == true and offset == -1, and mac == macsmac to the end of this block.
        bool finished = false;

        // True when the chunk is not entirely processed.
        // Offset is only increased by downloads, so (!offset) should always be true for uploads.
        bool notStarted() { return !finished && !offset; }

        // the very first record can be the macsmac calculation so far, from the start to some contiguous point
        bool isMacsmacSoFar() { return finished && offset == unsigned(-1); }
    };

    map<m_off_t, ChunkMAC> mMacMap;

    // we collapse the leading consecutive entries, for large files.
    // this is the map key for how far that collapsing has progressed
    m_off_t macsmacSoFarPos = -1;

    m_off_t progresscontiguous{0};

    // Where updateMacsmacProgress last reported a blocked fold, so that each blocked state is
    // logged once rather than on every merge. -1: none.
    m_off_t mFoldBlockedAt = -1;

    // Which upload merge entry point runs the shared merge loop.
    enum class UploadMerge
    {
        Http, // finishedUploadChunks: no entry at or below the condensed key (debug-checked)
        Ws, // finishedWsUploadChunks: entries at or below the condensed key are ignored
        Testing, // finishedUploadChunksForTesting: no check, no filter, no log
    };

    // Marks each entry of `macs` finished and stores it in this map, as the given entry point
    // does. Returns the number of ignored entries (UploadMerge::Ws only).
    size_t mergeFinishedUploadChunks(chunkmac_map& macs, UploadMerge mode);

public:
    // Chunk-MAC coverage of [0, fileSize): the condensed prefix plus one finished entry per
    // remaining chunk. macsmac() folds whatever entries exist, so a node key must only be built
    // from full coverage (SDK-6795).
    struct Coverage
    {
        size_t chunks = 0; // chunks in [0, fileSize)
        size_t missing = 0; // chunks without a finished MAC
        m_off_t firstMissing = -1; // start of the first such chunk, -1 if none
        // Missing chunks grouped into runs: (index of the first chunk, number of chunks).
        std::vector<std::pair<size_t, size_t>> missingRuns;
    };

    // "start+len,start+len,..." for event payloads; at most maxRuns runs, then ",...(+N)".
    static std::string formatChunkRuns(const std::vector<std::pair<size_t, size_t>>& runs,
                                       size_t maxRuns = 8);

    // The chunks that macsmac_gaps(g1, g2, g3, g4) leaves out, as runs of chunk indexes
    // (the gap bounds count map entries, so they are not chunk indexes themselves).
    std::vector<std::pair<size_t, size_t>> gapChunkRuns(size_t g1, size_t g2, size_t g3, size_t g4);

    // Which entries count. An upload needs the storage server's confirmation of each chunk
    // (finished). A background media upload only has the MACs computed when the app encrypted its
    // portions: encryption works on whole chunks, which are never marked finished there.
    enum class MacsNeeded
    {
        Confirmed,
        Computed,
    };

    Coverage coverage(m_off_t fileSize, MacsNeeded needed = MacsNeeded::Confirmed) const;

    bool coversWholeFile(m_off_t fileSize) const
    {
        return !coverage(fileSize).missing;
    }

    // True once a prefix of the chunk MACs is folded into the condensed entry.
    bool hasCondensedPrefix() const
    {
        return macsmacSoFarPos >= 0;
    }

    int64_t macsmac(SymmCipher *cipher);
    int64_t macsmac_gaps(SymmCipher *cipher, size_t g1, size_t g2, size_t g3, size_t g4);
    void serialize(string& d) const;
    bool unserialize(const char*& ptr, const char* end);
    void calcprogress(m_off_t size, m_off_t& chunkpos, m_off_t& completedprogress, m_off_t* sumOfPartialChunks = nullptr);
    m_off_t nextUnprocessedPosFrom(m_off_t pos);
    m_off_t expandUnprocessedPiece(m_off_t pos, m_off_t npos, m_off_t fileSize, m_off_t maxReqSize);
    m_off_t hasUnfinishedGap(m_off_t fileSize);
    void finishedUploadChunks(chunkmac_map& macs);
    // WS upload merge. A WS upload can re-send chunks whose MACs this map already folded into the
    // condensed prefix (resume, gap re-queue, restart from byte 0). Entries with a key at or below
    // the condensed key are ignored: a re-sent chunk has the same transfer key, CTR IV, offset and
    // bytes (the unchanged-file checks at restore and completion guarantee the bytes), so its MAC
    // is the one already folded, and merging it would break the fold. Returns the number of
    // ignored entries.
    size_t finishedWsUploadChunks(chunkmac_map& macs);
    bool finishedAt(m_off_t pos);
    m_off_t updateContiguousProgress(m_off_t fileSize);
    void updateMacsmacProgress(SymmCipher *cipher);
    void copyEntriesTo(chunkmac_map& other);
    m_off_t copyEntriesToUntilRaidlineBeforePos(m_off_t maxPos, chunkmac_map& other);
    void copyEntryTo(m_off_t pos, chunkmac_map& other);
    // SDK-6795 integrity tests only: removes the MAC of the chunk starting at pos, as an incomplete
    // merge would. False for a position inside the condensed prefix or without a MAC.
    bool dropChunkMacForTesting(m_off_t pos);
    // SDK-6820 tests only: merges `macs` as finished entries like finishedUploadChunks, without
    // its debug checks, so a test can build the stale below-fold states the fold loop repairs.
    void finishedUploadChunksForTesting(chunkmac_map& macs);
    void debugLogOuputMacs();

    void ctr_encrypt(m_off_t chunkid, SymmCipher *cipher, byte *chunkstart, unsigned chunksize, m_off_t startpos, int64_t ctriv, bool finishesChunk);
    void ctr_decrypt(m_off_t chunkid, SymmCipher *cipher, byte *chunkstart, unsigned chunksize, m_off_t startpos, int64_t ctriv, bool finishesChunk);
    void setProgressContiguous(const m_off_t p);
    void swap(chunkmac_map& other);

    size_t size() const
    {
        return mMacMap.size();
    }
    void clear()
    {
        mMacMap.clear();
        macsmacSoFarPos = -1;
        mFoldBlockedAt = -1;
        setProgressContiguous(0);
    }
};

struct CacheableWriter
{
    CacheableWriter(string& d);
    string& dest;

    void serializebinary(byte* data, size_t len);
    void serializecstr(const char* field, bool storeNull);  // may store the '\0' also for backward compatibility. Only use for utf8!  (std::string storing double byte chars will only store 1 byte)
    void serializepstr(const string* field);  // uses string size() not strlen
    void serializestring(const string& field);
    void serializestring(const std::wstring& field);
    void serializestring_u32(const string& field); // use uint32_t for the size field
    void serializecompressedu64(uint64_t field);
    void serializecompressedi64(int64_t field) { serializecompressedu64(static_cast<uint64_t>(field)); }

    // DO NOT add size_t or other types that are different sizes in different builds, eg 32/64 bit compilation
    void serializei8(int8_t field);
    void serializei32(int32_t field);
    void serializei64(int64_t field);
    void serializeu64(uint64_t field);
    void serializeu32(uint32_t field);
    void serializeu16(uint16_t field);
    void serializeu8(uint8_t field);
    void serializehandle(handle field);
    void serializenodehandle(handle field);
    void serializeNodeHandle(NodeHandle field);
    void serializebool(bool field);
    void serializebyte(byte field);
    void serializedouble(double field);
    void serializechunkmacs(const chunkmac_map& m);

    // Each class that might get extended should store expansion flags at the end
    // When adding new fields to an existing class, set the next expansion flag true to indicate they are present.
    // If you turn on the last flag, then you must also add another set of expansion flags (all false) after the new fields, for further expansion later.
    void serializeexpansionflags(bool b1 = false, bool b2 = false, bool b3 = false, bool b4 = false, bool b5 = false, bool b6 = false, bool b7 = false, bool b8 = false);
};

struct CacheableReader
{
    CacheableReader(const string& d);
    const char* ptr;
    const char* end;
    unsigned fieldnum;

    bool unserializebinary(byte* data, size_t len);
    bool unserializecstr(string& s, bool removeNull); // set removeNull if this field stores the terminating '\0' at the end
    bool unserializestring(std::wstring& s);
    bool unserializestring(string& s);
    bool unserializestring_u32(string& s);
    bool unserializecompressedu64(uint64_t& field);
    bool unserializecompressedi64(int64_t& field) { return unserializecompressedu64(reinterpret_cast<uint64_t&>(field)); }

    // DO NOT add size_t or other types that are different sizes in different builds, eg 32/64 bit compilation
    bool unserializei8(int8_t& s);
    bool unserializei32(int32_t& s);
    bool unserializei64(int64_t& s);
    bool unserializeu16(uint16_t &s);
    bool unserializeu32(uint32_t& s);
    bool unserializeu8(uint8_t& field);
    bool unserializeu64(uint64_t& s);
    bool unserializebyte(byte& s);
    bool unserializedouble(double& s);
    bool unserializehandle(handle& s);
    bool unserializenodehandle(handle& s);
    bool unserializeNodeHandle(NodeHandle& s);
    bool unserializebool(bool& s);
    bool unserializechunkmacs(chunkmac_map& m);
    bool unserializefingerprint(FileFingerprint& fp);
    bool unserializedirection(direction_t& field);  // historic; size varies by compiler.  todo: Remove when we next roll the transfer db version

    bool unserializeexpansionflags(unsigned char field[8], unsigned usedFlagCount);

    void eraseused(string& d); // must be the same string, unchanged
    bool hasdataleft() { return end > ptr; }
};

struct FileAccess;
struct InputStreamAccess;
class SymmCipher;

/*******************\
*     CRC UTILS     *
\*******************/
constexpr std::uint64_t LEGACY_CRC_WINDOW_BYTES = 64; // 4 * sizeof(FileFingerprint::crc)
constexpr unsigned LEGACY_CRC_LANES = 4;
constexpr unsigned LEGACY_CRC_BLOCKS_PER_LANE = 32;
constexpr std::uint32_t LEGACY_SPARSE_DENOM =
    static_cast<std::uint32_t>(LEGACY_CRC_LANES * LEGACY_CRC_BLOCKS_PER_LANE - 1); // 127

// The old buggy 32-bit computation could only overflow once (size - windowBytes) * idx crosses
// 2^32.
constexpr std::uint64_t LEGACY_OVERFLOW_MIN_SIZE =
    (static_cast<std::uint64_t>(std::numeric_limits<std::uint32_t>::max()) / LEGACY_SPARSE_DENOM) +
    LEGACY_CRC_WINDOW_BYTES;

[[nodiscard]] bool
    computeLegacyBuggySparseCrcFA(MegaClient& mc,
                                  const LocalPath& path,
                                  const m_off_t expectedSize,
                                  std::array<std::int32_t, LEGACY_CRC_LANES>& crcOut);

[[nodiscard]] bool
    computeLegacyBuggySparseCrcIA(MegaClient& mc,
                                  const LocalPath& path,
                                  const m_off_t expectedSize,
                                  std::array<std::int32_t, LEGACY_CRC_LANES>& crcOut);

[[nodiscard]] m_off_t legacySparseOffset32Bug(const m_off_t size,
                                              const unsigned lane,
                                              const unsigned block) noexcept;

bool areCrcEqual(const FingerprintCrc& lhs, const FingerprintCrc& rhs);

/*******************\
*   METAMAC UTILS   *
\*******************/
static constexpr int64_t INVALID_META_MAC{0xFFFFFFFF};

/**
 * @brief Result of MAC comparison between local file and node.
 *
 * Used by CompareLocalFileMetaMacWithNodeKey to return extended information
 * for diagnostics and event reporting (e.g., event 800036).
 * @note `errorCode` has the following meanings:
 * - `0`: The MAC was computed; `areEqualMacs` is meaningful.
 * - Negative: A MEGA error code.
 *   - `API_EINCOMPLETE`: Cancelled; no MAC was computed.
 *   - `API_EKEY`: The node key was unusable. This is set for an invalid key length, or by a
 *     caller such as `CollisionChecker::CompareLocalFileMetaMac` when the node has no key.
 * - Positive: An OS error during MAC generation, such as `EIO` on POSIX or
 *   `ERROR_HANDLE_EOF` on Windows.
 *
 * When `errorCode` is non-zero, `areEqualMacs == false` does not imply that the items differ.
 */
struct MacComparisonResult
{
    bool areEqualMacs{false};
    int64_t localMac{INVALID_META_MAC};
    int64_t remoteMac{INVALID_META_MAC};
    int errorCode{0};
};

std::pair<bool, int64_t> generateMetaMac(SymmCipher& cipher,
                                         FileAccess& ifAccess,
                                         const int64_t iv,
                                         std::optional<std::string> pathStr);

std::pair<bool, int64_t> generateMetaMac(SymmCipher &cipher, InputStreamAccess &isAccess, const int64_t iv);

/**
 * @brief Check if two file nodes are equal by comparing their MetaMACs.
 *
 * @param nodeKey_a The first node encryption key from which we will get the first MetaMAC.
 * @param nodeKey_b The second node encryption key from which we will get the second MetaMAC.
 * @return true if both MetaMACs, false otherwise.
 */
bool areEqualNodesByMetaMac(const std::string& nodeKey_a, const std::string& nodeKey_b);

/**
 * @brief Compares local file MAC with node's MAC from its key.
 *
 * @param fa Pointer to FileAccess object for reading the local file.
 * @param nodeKey The node's encryption key containing the MAC.
 * @param type The node type for cipher initialization.
 * @param pathStr Optional path string for logging.
 * @param cancelToken Token to abort the potentially long MAC computation.
 * @return MacComparisonResult with both MACs and an error status. Check errorCode before reading
 *         areEqualMacs: it is API_EINCOMPLETE when cancelled, and a comparison that did not
 *         complete is not a mismatch.
 */
MacComparisonResult CompareLocalFileMetaMacWithNodeKey(FileAccess* fa,
                                                       const std::string& nodeKey,
                                                       int type,
                                                       std::optional<std::string> pathStr,
                                                       CancelToken cancelToken);

/**
 * @brief Compares local file MAC with the node's MAC.
 *
 * Convenience wrapper over CompareLocalFileMetaMacWithNodeKey, taking the key, type and path
 * from the node.
 *
 * @param fa Pointer to FileAccess object for reading the local file.
 * @param node The node whose key holds the MAC to compare against.
 * @param cancelToken Token to abort the potentially long MAC computation.
 * @return MacComparisonResult with both MACs and an error status. Check errorCode before reading
 *         areEqualMacs: it is API_EINCOMPLETE when cancelled, and a comparison that did not
 *         complete is not a mismatch.
 */
MacComparisonResult CompareLocalFileMetaMacWithNode(FileAccess* fa,
                                                    Node* node,
                                                    CancelToken cancelToken);

/**
 * @brief Generates local METAMAC (from local file) and remote METAMAC (from a Node)
 * @param fa Pointer to FileAccess object for file operations
 * @param nodeKey The node's encryption key
 * @param type The node type
 * @return A pair containing the local and remote METAMACs
 */
std::pair<int64_t, int64_t> genLocalAndRemoteMetaMac(FileAccess* fa,
                                                     const std::string& nodeKey,
                                                     int type,
                                                     std::optional<std::string> pathStr);

/**
 * @brief Compares two fingerprints (excluding mtime) and two METAMACs.
 *
 * @param fp1 First Fingerprint to be compared.
 * @param fp2 Second Fingerprint to be compared.
 * @param metamac1 First MetaMac to be compared.
 * @param metamac2 Second MetaMac to be compared.
 * @note fpX and metamacX corresponds to the same item
 * @return `node_comparison_result` indicating the comparison result:
 *      - NODE_COMP_EQUAL: Fingerprints (also mtime is equal) and METAMACs match
 *      - NODE_COMP_DIFFERS_FP: Node types mismatch or fingerprints differ in something more than
 * mtime (CRC, Size, isValid).
 *      - NODE_COMP_DIFFERS_MTIME: Fingerprints differ in mtime but METAMACs match.
 *      - NODE_COMP_DIFFERS_MAC: METAMACs differ.
 */
node_comparison_result CompareMacAndFpExcludingMtime(const FileFingerprint& fp1,
                                                     const FileFingerprint& fp2,
                                                     const int64_t metamac1,
                                                     const int64_t metamac2);

/**
 * @brief Compares node's fingerprint and METAMAC with fingerprint and METAMAC provided as params
 * (Excluding mtime)
 *
 * @param node Pointer to the remote node to compare with.
 * @param fp Fingerprint to be compared.
 * @param precalcMetamac Precalculated METAMAC to be compared.
 *
 * @return A value of type `node_comparison_result` indicating the comparison result:
 *      - NODE_COMP_EREAD: Error reading the local file.
 *      - NODE_COMP_EQUAL: Fingerprints (also mtime is equal) and METAMACs match
 *      - NODE_COMP_DIFFERS_FP: Node types mismatch or fingerprints differ in something more than
 * mtime (CRC, Size, isValid).
 *      - NODE_COMP_DIFFERS_MTIME: Fingerprints differ in mtime but METAMACs match.
 *      - NODE_COMP_DIFFERS_MAC: METAMACs differ.
 */
node_comparison_result CompareNodeWithProvidedMacAndFpExcludingMtime(const Node* node,
                                                                     const FileFingerprint& fp,
                                                                     const int64_t precalcMetamac);

/**
 * @brief Compares a local file with a node based on fingerprint (Excluding mtime) and METAMAC.
 *
 * This function checks whether a local file matches a remote node by comparing:
 * 1. The fingerprint of the local file with the fingerprint of the node.
 * 2. The METAMAC (Message Authentication Code) of the local file with the METAMAC generated from
 node key.
 *
 * @param client reference to the MegaClient instance.
 * @param path Local path to the file to be compared.
 * @param fp Fingerprint of the local file to be compared.
 * @param node Pointer to the node to compare with.
 * @param cancelToken Token to abort the potentially long MAC computation.
 *
 * @return A pair of {`node_comparison_result`, metamac}.
 *     `node_comparison_result` indicates:
 *      - NODE_COMP_EARGS: Invalid arguments
 *      - NODE_COMP_EREAD: Error reading the local file.
 *      - NODE_COMP_EQUAL: Fingerprints (also mtime is equal) and METAMACs match
 *      - NODE_COMP_DIFFERS_FP: Node types mismatch or fingerprints differ in something more than
 mtime (CRC, Size, isValid).
 *      - NODE_COMP_DIFFERS_MTIME: Fingerprints differ in mtime but METAMACs match.
 *      - NODE_COMP_DIFFERS_MAC: METAMACs differ.
 *      - NODE_COMP_CANCELLED: MAC computation was cancelled; no mismatch event is reported.
 */
std::pair<node_comparison_result, int64_t>
    CompareLocalFileWithNodeMacAndFpExludingMtime(MegaClient& client,
                                                  const LocalPath& path,
                                                  const FileFingerprint& fp,
                                                  const Node* node,
                                                  CancelToken cancelToken);

// Helper class for MegaClient.  Suitable for expansion/templatizing for other use caes.
// Maintains a small thread pool for executing independent operations such as encrypt/decrypt a block of data
// The number of threads can be 0 (eg. for helper MegaApi that deals with public folder links) in which case something queued is
// immediately executed synchronously on the caller's thread
struct MegaClientAsyncQueue
{
    void push(std::function<void(SymmCipher&)> f, bool discardable);
    void clearDiscardable();

    MegaClientAsyncQueue(Waiter& w, unsigned threadCount);
    ~MegaClientAsyncQueue();

private:
    Waiter& mWaiter;
    std::mutex mMutex;
    std::condition_variable mConditionVariable;

    struct Entry
    {
        bool discardable = false;
        std::function<void(SymmCipher&)> f;
        Entry(bool disc, std::function<void(SymmCipher&)>&& func)
             : discardable(disc), f(func)
        {}
    };

    std::deque<Entry> mQueue;
    std::vector<std::thread> mThreads;
    SymmCipher mZeroThreadsCipher;

    void asyncThreadLoop();
};

template<class T>
struct ThreadSafeDeque
{
    // Just like a deque, but thread safe so that a separate thread can receive filesystem notifications as soon as they are available.
    // When we try to do that on the same thread, the processing of queued notifications is too slow so more notifications bulid up than
    // have been processed, so each time we get the outstanding ones from the buffer we gave to the OS, we need to give it an even
    // larger buffer to write into, otherwise it runs out of space before this thread is idle and can get the next batch from the buffer.
protected:
    std::deque<T> mNotifications;
    std::mutex m;

public:

    bool peekFront(T& t)
    {
        std::lock_guard<std::mutex> g(m);
        if (!mNotifications.empty())
        {
            t = mNotifications.front();
            return true;
        }
        return false;
    }

    bool popFront(T& t)
    {
        std::lock_guard<std::mutex> g(m);
        if (!mNotifications.empty())
        {
            t = std::move(mNotifications.front());
            mNotifications.pop_front();
            return true;
        }
        return false;
    }

    void unpopFront(const T& t)
    {
        std::lock_guard<std::mutex> g(m);
        mNotifications.push_front(t);
    }

    void pushBack(T&& t)
    {
        std::lock_guard<std::mutex> g(m);
        mNotifications.push_back(t);
    }

    bool empty()
    {
        std::lock_guard<std::mutex> g(m);
        return mNotifications.empty();
    }

    size_t size()
    {
        std::lock_guard<std::mutex> g(m);
        return mNotifications.size();
    }

    std::deque<T> popAll()
    {
        std::lock_guard<std::mutex> g(m);
        std::deque<T> batch;
        batch.swap(mNotifications);
        return batch;
    }
};

template<class K, class V>
class ThreadSafeKeyValue
{
    // This is a thread-safe key-value container restricted to accepting only numeric values.
    // Only the needed interfaces were implemented. Add new ones as they become useful.
public:
    std::unique_ptr<V> get(const K& key) const
    {
        std::shared_lock lock(mMutex);
        auto it = mStorage.find(key);
        return it == mStorage.end() ? nullptr : std::make_unique<V>(it->second);
    }

    void set(const K& key, const V& value)
    {
        std::unique_lock lock(mMutex);
        mStorage[key] = value;
    }

    void clear()
    {
        std::unique_lock lock(mMutex);
        return mStorage.clear();
    }

private:
    mutable std::shared_mutex mMutex;
    std::map<K, V> mStorage;
};

template<typename CharT>
struct UnicodeCodepointIteratorTraits;

template<>
struct UnicodeCodepointIteratorTraits<char>
{
    static ptrdiff_t get(int32_t& codepoint, const char* m, const char* n)
    {
        assert(m && n && m < n);

        return utf8proc_iterate(reinterpret_cast<const uint8_t*>(m),
                                n - m,
                                &codepoint);
    }

    static size_t length(const char* s)
    {
        assert(s);

        return strlen(s);
    }
}; // UnicodeCodepointIteratorTraits<char>

template<>
struct UnicodeCodepointIteratorTraits<wchar_t>
{
    static ptrdiff_t get(int32_t& codepoint, const wchar_t* m, const wchar_t* n)
    {
        assert(m && n && m < n);

        using UnsignedWChar = std::make_unsigned_t<wchar_t>;

        // wchar_t width and signedness is not guaranteed.
        // Read the raw code unit bits as unsigned first, then widen.
        const auto current = static_cast<uint32_t>(static_cast<UnsignedWChar>(*m));

        // Are we looking at a high surrogate?
        if ((current >> 10) == 0x36)
        {
            if (n - m < 2)
            {
                // Nope, the string is malformed.
                return -1;
            }

            const auto next = static_cast<uint32_t>(static_cast<UnsignedWChar>(m[1]));

            if ((next >> 10) != 0x37)
            {
                return -1;
            }

            const auto lo = static_cast<int32_t>(next & 0x3ffu);
            const auto hi = static_cast<int32_t>(current & 0x3ffu);
            const auto addend = (hi << 10) | lo;

            // Store effective code point.
            codepoint = 0x10000 + addend;

            return 2;
        }

        // Are we looking at a low surrogate?
        if ((current >> 10) == 0x37)
        {
            // Then the string is malformed.
            return -1;
        }

        // Code point is encoded by a single code unit.
        codepoint = static_cast<int32_t>(current);

        return 1;
    }

    static size_t length(const wchar_t* s)
    {
        assert(s);

        return wcslen(s);
    }
}; // UnicodeCodepointIteratorTraits<wchar_t>

template<typename CharT>
class UnicodeCodepointIterator
{
public:
    using traits_type = UnicodeCodepointIteratorTraits<CharT>;

    UnicodeCodepointIterator(const CharT* s, size_t length)
      : mCurrent(s)
      , mEnd(s + length)
    {
    }

    explicit UnicodeCodepointIterator(const std::basic_string<CharT>& s)
      : UnicodeCodepointIterator(s.data(), s.size())
    {
    }

    explicit UnicodeCodepointIterator(const CharT* s)
      : UnicodeCodepointIterator(s, traits_type::length(s))
    {
    }

    UnicodeCodepointIterator(const UnicodeCodepointIterator& other)
      : mCurrent(other.mCurrent)
      , mEnd(other.mEnd)
    {
    }

    UnicodeCodepointIterator()
      : mCurrent(nullptr)
      , mEnd(nullptr)
    {
    }

    UnicodeCodepointIterator& operator=(const UnicodeCodepointIterator& rhs)
    {
        if (this != &rhs)
        {
            mCurrent = rhs.mCurrent;
            mEnd = rhs.mEnd;
        }

        return *this;
    }

    bool operator==(const UnicodeCodepointIterator& rhs) const
    {
        return mCurrent == rhs.mCurrent && mEnd == rhs.mEnd;
    }

    bool operator!=(const UnicodeCodepointIterator& rhs) const
    {
        return !(*this == rhs);
    }

    bool end() const
    {
        return mCurrent == mEnd;
    }

    int32_t get()
    {
        int32_t result = 0;

        if (mCurrent < mEnd)
        {
            ptrdiff_t nConsumed = traits_type::get(result, mCurrent, mEnd);
            assert(nConsumed > 0);
            mCurrent += nConsumed;
        }

        return result;
    }

    bool match(const int32_t character)
    {
        if (peek() != character)
        {
            return false;
        }

        get();

        return true;
    }

    int32_t peek() const
    {
        int32_t result = 0;

        if (mCurrent < mEnd)
        {
            #ifndef NDEBUG
            ptrdiff_t nConsumed =
            #endif
                traits_type::get(result, mCurrent, mEnd);
            assert(nConsumed > 0);
        }

        return result;
    }

private:
    const CharT* mCurrent;
    const CharT* mEnd;
}; // UnicodeCodepointIterator<CharT>

template<typename CharT>
UnicodeCodepointIterator<CharT> unicodeCodepointIterator(const std::basic_string<CharT>& s)
{
    return UnicodeCodepointIterator<CharT>(s);
}

template<typename CharT>
UnicodeCodepointIterator<CharT> unicodeCodepointIterator(const CharT* s, size_t length)
{
    return UnicodeCodepointIterator<CharT>(s, length);
}

template<typename CharT>
UnicodeCodepointIterator<CharT> unicodeCodepointIterator(const CharT* s)
{
    return UnicodeCodepointIterator<CharT>(s);
}

inline int hexval(const int c)
{
    return ((c & 0xf) + (c >> 6)) | ((c >> 3) & 0x8);
}

bool islchex_high(const int c);
bool islchex_low(const int c);

// gets a safe url by replacing private parts to be used in logs
std::string getSafeUrl(const std::string &posturl);

bool readLines(FileAccess& ifAccess, string_vector& destination);
bool readLines(InputStreamAccess& isAccess, string_vector& destination);
bool readLines(const std::string& input, string_vector& destination);

bool wildcardMatch(const string& text, const string& pattern);
bool wildcardMatch(const char* text, const char* pattern);

struct MEGA_API FileSystemAccess;

// generate a new drive id
handle generateDriveId(PrnGen& rng);

// return API_OK if success and set driveID handle to the drive id read from the drive,
// otherwise return error code and set driveId to UNDEF
error readDriveId(FileSystemAccess& fsAccess, const char* pathToDrive, handle& driveId);
error readDriveId(FileSystemAccess& fsAccess, const LocalPath& pathToDrive, handle& driveId);

// return API_OK if success, otherwise error code
error writeDriveId(FileSystemAccess& fsAccess, const char* pathToDrive, handle driveId);

int platformGetRLimitNumFile();

bool platformSetRLimitNumFile(int newNumFileLimit = -1);

void debugLogHeapUsage();

bool haveDuplicatedValues(const string_map& readableVals, const string_map& b64Vals);

struct SyncTransferCount
{
    bool operator==(const SyncTransferCount& rhs) const;
    bool operator!=(const SyncTransferCount& rhs) const;
    void operator-=(const SyncTransferCount& rhs);
    void clearPendingValues();

    uint32_t mCompleted = 0;
    uint32_t mPending = 0;
    uint64_t mCompletedBytes = 0;
    uint64_t mPendingBytes = 0;
};

struct SyncTransferCounts
{
    bool operator==(const SyncTransferCounts& rhs) const;
    bool operator!=(const SyncTransferCounts& rhs) const;
    void operator-=(const SyncTransferCounts& rhs);

    // returns progress 0.0 to 1.0
    double progress(m_off_t inflightProgress) const;
    m_off_t pendingTransferBytes() const;
    void clearPendingValues();

    SyncTransferCount mDownloads;
    SyncTransferCount mUploads;
};

// creates a new id filling `id` with random bytes, up to `length`
void resetId(char* id, size_t length, PrnGen& rng);

// write messsage and strerror(aerrno) to log as an error
void reportError(const std::string& message, int aerrno = -1);

#ifdef WIN32

// as per (non C library standard) unix API
inline void sleep(int sec) {
    Sleep(sec * 1000);
}

// as per (non C library standard) unix API
// sleep for given number of microseconds
inline void usleep(int microsec) {
    Sleep(microsec / 1000);
}

// print messgae: error-num: error-description
void reportWindowsError(const std::string& message, DWORD error = 0xFFFFFFFF);

#endif // WIN32

// returns the direction type of a connection
string connDirectionToStr(direction_t directionType);

// Translate retry reason into a human-friendly string.
const char* toString(retryreason_t reason);

// Wrapper functions for std::isspace and std::isdigit
// Not considering EOF values

/**
 * @brief Checks if a character is a whitespace character.
 *
 * @param ch The character to check
 * @return true if the character is a space, otherwise returns false.
 */
bool is_space(unsigned int ch);

/**
 * @brief Checks if a character is a digit.
 *
 * @param ch The character to check
 * @return true if the character is a digit (0-9), otherwise returns false.
 */
bool is_digit(unsigned int ch);

template<typename Container = std::set<std::string>>
Container splitString(const string& str, char delimiter)
{
    Container tokens;
    std::string token;
    std::istringstream tokenStream(str);
    while (std::getline(tokenStream, token, delimiter))
    {
        tokens.insert(tokens.end(), token);
    }

    return tokens;
}

template<typename Iter>
std::string joinStrings(
    const Iter begin,
    const Iter end,
    const std::string& separator,
    const std::function<std::string(const std::string&)> transform =
        [](const std::string& a) -> std::string
    {
        return a;
    })
{
    Iter position = begin;
    std::string result;
    if (position != end)
    {
        result += transform(*position++);
    }

    while (position != end)
    {
        result += separator + transform(*position++);
    }
    return result;
}

static constexpr char WILDCARD_MATCH_ONE = '?';
static constexpr char WILDCARD_MATCH_ALL = '*';
static constexpr char ESCAPE_CHARACTER = '\\';

std::string escapeWildCards(const std::string& pattern);

/**
 * @class TextPattern
 * @brief Helper class to store a text that will be used in a regex like search
 *
 * It stores the original text and an associated pattern to be used directly in the search adding
 * wild cards in both sides of the original text if needed. Example:
 * - text: hello -> pattern: *hello*
 * - text: * -> pattern: *
 *
 */
class TextPattern
{
public:
    TextPattern(const std::string& text);
    TextPattern(const char* text);

    TextPattern() = default;
    ~TextPattern() = default;
    TextPattern(const TextPattern& other) = default;
    TextPattern& operator=(const TextPattern& other) = default;
    TextPattern(TextPattern&& other) noexcept = default;
    TextPattern& operator=(TextPattern&& other) noexcept = default;

    const std::string& getText() const
    {
        return mText;
    }

    const std::string& getPattern() const
    {
        return mPattern;
    }

private:
    std::string mText;
    std::string mPattern;

    void recalcPattern();
    static bool isOnlyWildCards(const std::string& text);
};

std::set<std::string>::iterator getTagPosition(std::set<std::string>& tokens,
                                               const std::string& pattern,
                                               const bool stripAccents = true);

/*
 * Compare two UTF-8 strings for equality where the first string is
 * a "LIKE" expression. It is case and aceent insensitive.
 *
 * @param pattern the like pattern
 * @param str the UFT-8 string to compare against
 * @param esc the escape character
 * @param stripAccents True if accents should be stripped before comparison.
 *
 * @return true if the are the same and false if they are different
 */
bool likeCompare(const char* pattern,
                 const char* str,
                 const UChar32 esc = static_cast<UChar32>(ESCAPE_CHARACTER),
                 const bool stripAccents = true);

// Get the current process ID
unsigned long getCurrentPid();

// Convenience.
template<typename T>
struct IsStringType : std::false_type { };

template<>
struct IsStringType<std::string> : std::true_type { };

template<>
struct IsStringType<std::wstring> : std::true_type { };

// Retrieve a file's extension.
template<typename StringType>
auto extensionOf(const StringType& path, std::string& extension) ->
    typename std::enable_if<IsStringType<StringType>::value, bool>::type;

template<typename StringType>
auto extensionOf(const StringType& path) ->
    typename std::enable_if<IsStringType<StringType>::value, std::string>::type;

/**
 * @brief Remove the dot for a string beginning with '.'
 */
template<typename StringType>
StringType removeDot(StringType&& s)
{
    if (!s.empty() && s.front() == '.')
        s.erase(0, 1);
    return s;
}

// Translate a character representing a hexadecimal digit to an integer.
template<typename T>
auto fromHex(char character)
  -> typename std::enable_if<std::is_integral<T>::value,
                             std::pair<T, bool>
                            >::type
{
    // Ensure the character's in lowercase.
    character |= ' ';

    // Character's a decimal digit.
    if (character >= '0' && character <= '9')
        return std::make_pair(static_cast<T>(character - '0'), true);

    // Character's a hexadecimal digit.
    if (character >= 'a' && character <= 'f')
        return std::make_pair(static_cast<T>(character - 'W'), true);

    // Character's not a valid hexadecimal digit.
    return std::make_pair(0, false);
}

// Translate a string of hexadecimal digits to an integer.
//
// NOTE: The string should be trimmed of any whitespace.
template<typename T>
auto fromHex(const char* current, const char* end)
  -> typename std::enable_if<std::is_integral<T>::value,
                             std::pair<T, bool>
                            >::type
{
    // What's the largest value that T can represent?
    constexpr auto maximum = std::numeric_limits<T>::max();

    // Convenience.
    constexpr auto undefined = std::make_pair(T{}, false);

    // An empty string doesn't contain a valid hex number.
    if (current == end)
        return undefined;

    // Our accumulated value.
    T value{};

    for ( ; current != end; ++current)
    {
        // Try and convert the current character to an integer.
        auto result = fromHex<T>(*current);

        // Character wasn't a valid hexadecimal digit.
        if (!result.second)
            return undefined;

        // Make sure we don't wrap.
        if (value && maximum / value < 16)
            return undefined;

        // Scale the value by 16.
        value *= 16;

        // Again, make sure we don't wrap.
        if (maximum - value < result.first)
            return undefined;

        // Include the new digit in our running total.
        value += result.first;
    }

    // Return value to caller.
    return std::make_pair(value, true);
}

template<typename T>
auto fromHex(const char* begin, std::size_t size)
  -> typename std::enable_if<std::is_integral<T>::value,
                             std::pair<T, bool>
                            >::type
{
    return fromHex<T>(begin, begin + size);
}

// Translate a string of hexadecimal digits to an integer.
//
// NOTE: The string should be trimmed of any whitespace.
template<typename T>
auto fromHex(const std::string& value)
  -> typename std::enable_if<std::is_integral<T>::value,
                             std::pair<T, bool>
                            >::type
{
    return fromHex<T>(value.data(), value.size());
}

// Convenience.
using SplitFragment =
  std::pair<const char*, std::size_t>;

using SplitResult =
  std::pair<SplitFragment, SplitFragment>;

// Split a string into two halves around a specific delimiter.
//
// NOTE: The second half includes the delimiter, if present.
SplitResult split(const char* begin, const char* end, char delimiter);
SplitResult split(const char* begin, const std::size_t size, char delimiter);
SplitResult split(const std::string& value, char delimiter);

/**
 * @brief Compares two utf8 strings using natural sorting
 *
 * This function uses icu collator
 *
 * @param i Pointer to a null-terminated utf-8 string.
 * @param j Pointer to a null-terminated utf-8 string.
 *
 * @returns 0 if i == j, negative if i < j, otherwise positive
 */
[[nodiscard]] int naturalsorting_compare(const char* i, const char* j);

/**
 * @brief Compares two utf8 strings using natural sorting
 *
 * This function uses icu collator
 *
 * @param i Pointer to a utf-8 string.
 * @param iSize Size of the first utf-8 string.
 * @param j Pointer to a utf-8 string.
 * @param jSize Size of the second utf-8 string.
 *
 * @returns 0 if i == j, negative if i < j, otherwise positive
 */
[[nodiscard]] int naturalsorting_compare(const char* i, int iSize, const char* j, int jSize);

/**
 * @class NaturalSortingComparator
 * @brief A helper struct to be used in container templates such as std::set to force natural
 * sorting
 */
struct NaturalSortingComparator
{
    bool operator()(const std::string& lhs, const std::string& rhs) const
    {
        return naturalsorting_compare(lhs.c_str(), rhs.c_str()) < 0;
    }
};

/**
 * @class MrProper
 *
 * @brief Ensures execution of a cleanup function when the object goes out of scope.
 *
 * It accepts a std::function<void()> during construction, which it executes once upon destruction.
 * This is useful for resource management and ensuring cleanup in cases of exceptions.
 *
 * Example usage:
 *     void function() {
 *         MrProper cleaner([](){ std::cout << "Cleanup action executed.\n"; });
 *         // Any code here that might throw or return early
 *     }
 *
 * The class is non-copyable and non-movable to ensure the cleanup action is tightly bound to the
 * scope where it is declared.
 */
struct MrProper
{
    using CleanupFunction = std::function<void()>;
    CleanupFunction mOnRelease;

    ~MrProper()
    {
        mOnRelease();
    }

    explicit MrProper(std::function<void()> f):
        mOnRelease(f)
    {}

    MrProper() = delete;
    MrProper(const MrProper&) = delete;
    MrProper(MrProper&&) = delete;
    MrProper& operator=(const MrProper&) = delete;
    MrProper& operator=(MrProper&&) = delete;
};

/**
 * @brief Ensures the given string has an asterisk in front and back. If the string is empty, "*" is
 * returned.
 *
 * @note The input argument is passed by copy intentionally to operate on it.
 */
std::string ensureAsteriskSurround(std::string str);

/**
 * @brief Returns the index where the last '.' can be found in the fileName
 *
 * If there is not '.' in the input string, fileName.size() is returned
 *
 * @note This index is intended to be used with std::string::substr like:
 * size_t dotPos = fileExtensionDotPosition(fileName);
 * std::stirng basename = fileName.substr(0, dotPos);
 * std::stirng extension = fileName.substr(dotPos); // It will contain the '.' if present
 */
size_t fileExtensionDotPosition(const std::string& fileName);

// Helper function to combine hashes
inline uint64_t hashCombine(uint64_t seed, uint64_t value)
{
    // the magic number is the twos complement version of the golden ratio
    return seed ^ (value + 0x9e3779b97f4a7c15 + (seed << 12) + (seed >> 4));
}

/**
 * @class Timer
 * @brief A very simple helper struct to measure performance of some code pieces while developing a
 * time consuming part or refactoring.
 *
 * Example usage:
 * void exampleFunction() {
 *     {
 *         Timer t("Elapsed time: ", " ms");
 *         // Code block whose execution time you want to measure
 *         std::this_thread::sleep_for(std::chrono::milliseconds(100)); // Simulate work
 *     } // Timer destructs here, and the elapsed time is printed.
 * }
 */
template<typename DurUnit = std::chrono::milliseconds>
struct Timer
{
    Timer(const std::string& prefixMsg = "", const std::string& posfixMsg = ""):
        mPreMsg{prefixMsg},
        mPosMsg{posfixMsg},
        mStartTime{std::chrono::steady_clock::now()} // Correct initialization
    {}

    ~Timer()
    {
        const auto end = std::chrono::steady_clock::now();
        const auto dur = end - mStartTime; // Duration between start and end
        std::cout << mPreMsg << std::chrono::duration_cast<DurUnit>(dur).count() << mPosMsg << "\n";
    }

private:
    std::string mPreMsg;
    std::string mPosMsg;
    std::chrono::time_point<std::chrono::steady_clock> mStartTime; // Fixed time_point type
};

/**
 * @brief Returns std::this_thread:get_id() converted to a string
 */
std::string getThisThreadIdStr();

/**
 * @brief Converts a number of any arithmetic type to its string representation.
 *
 * @tparam T The type of the number to be converted. It must be an arithmetic type (e.g., int,
 * float, double).
 *
 * @param number The number to be converted to a string.
 * @return A `std::string` representing the number. If conversion fails or the type is not
 * arithmetic, an empty string is returned.
 *
 * @note This function only supports arithmetic types. The function will return an empty string if
 * the number cannot be successfully converted.
 */
template<typename T>
std::string numberToString(T number)
{
    static_assert(std::is_arithmetic_v<T>, "invalid numeric type");

    char buffer[64];
    if (auto [ptr, ec] = std::to_chars(buffer, buffer + sizeof(buffer), number); ec == std::errc())
    {
        return std::string(buffer, ptr);
    }

    return {};
}

/**
 * @brief Converts an string to a number of any aritmetic type.
 *
 * @tparam T The type of the number to be converted to. It must be an arithmetic type (e.g., int,
 * float, double).
 *
 * @param sv The string to be converted to a number
 * @return The numeric value contained in a std::optional<T>. std::nullpopt if the conversion fails.
 */
template<typename T>
std::optional<T> stringToNumber(const std::string_view sv)
{
    static_assert(std::is_arithmetic_v<T>, "invalid numeric type");
    T r;
    if (std::from_chars(sv.data(), sv.data() + sv.size(), r).ec == std::errc())
        return r;
    return std::nullopt;
}

/**
 * @brief Represents a range of unsigned integers, providing an iterator-based interface for
 * iteration.
 *
 * The Range class allows to create a range of unsigned integers, which can be used in
 * for-each loops or other iteration contexts.
 *
 * The range is of type [start, end), i.e., "start" is inclusive, "end" is exclusive.
 * 'start' should be smaller than 'end'. Otherwise the 'start' value will be truncated to the 'end'
 * value, resulting in an empty Range.
 */
class Range
{
public:
    Range(const unsigned start, const unsigned end):
        mStart(start),
        mEnd(end)
    {
        if (mStart > mEnd)
        {
            mStart = mEnd;
        }
    }

    class Iterator
    {
    public:
        using value_type = unsigned;
        using difference_type = std::ptrdiff_t;
        using pointer = const unsigned*;
        using reference = const unsigned&;
        using iterator_category = std::input_iterator_tag;

        explicit Iterator(const unsigned current):
            mCurrent(current)
        {}

        unsigned operator*() const
        {
            return mCurrent;
        }

        Iterator& operator++()
        {
            ++mCurrent;
            return *this;
        }

        bool operator!=(const Iterator& other) const
        {
            return mCurrent != other.mCurrent;
        }

    private:
        unsigned mCurrent;
    };

    Iterator begin() const
    {
        return Iterator(mStart);
    }

    Iterator end() const
    {
        return Iterator(mEnd);
    }

    size_t size() const
    {
        return mEnd - mStart;
    }

    bool empty() const
    {
        return !size();
    }

private:
    unsigned mStart;
    unsigned mEnd;
};

/**
 * @brief Generates a Range object from a starting value to an ending value.
 *
 * This function provides a convenient way to create a Range without directly constructing it.
 *
 * Example:
 * @code
 * for (const auto i : range(2, 6)) // Iterates over 2, 3, 4, 5
 * {
 *     std::cout << i << "\n";
 * }
 * @endcode
 *
 * @param start The starting value of the range (inclusive).
 * @param end The ending value of the range (exclusive). Expected to be greater than 'start'.
 * Otherwise the returned Range will start from 'end' (i.e., empty Range).
 * @return A Range object representing the specified range.
 */
inline Range range(const unsigned start, const unsigned end)
{
    return Range(start, end);
}

/**
 * @brief Overload of range() that generates a Range from 0 to the specified ending value.
 *
 * Example:
 * @code
 * for (const auto i : range(5)) // Iterates over 0, 1, 2, 3, 4
 * {
 *     std::cout << i << "\n";
 * }
 * @endcode
 *
 * @param end The ending value of the range (exclusive).
 * @return A Range object representing the range from 0 to end.
 */
template<typename T, std::enable_if_t<std::is_integral_v<T> && !std::is_same_v<T, bool>, int> = 0>
inline Range range(const T end)
{
    if constexpr (std::is_signed_v<T>)
    {
        if (end <= 0)
        {
            return Range(0u, 0u);
        }
    }
    return Range(0u, static_cast<unsigned>(end));
}

/**
 * @brief Returns std::nullopt if opt is negative, std::optional<T>{opt} otherwise
 */
template<typename T>
constexpr std::optional<T> convertIfPositive(const int opt)
{
    return opt < 0 ? std::nullopt : std::optional<T>{opt};
}

inline std::optional<std::string> charPtrToStrOpt(const char* s)
{
    return s ? std::optional{s} : std::nullopt;
}

inline std::optional<std::string_view> charPtrToStrViewOpt(const char* s)
{
    return s ? std::optional{s} : std::nullopt;
}

template<typename T>
T* getPtr(std::optional<T>& opt) noexcept
{
    return opt.has_value() ? std::addressof(opt.value()) : nullptr;
}

template<typename T>
const T* getPtr(const std::optional<T>& opt) noexcept
{
    return opt.has_value() ? std::addressof(opt.value()) : nullptr;
}

inline const char* getConstCharPtr(const std::optional<std::string>& opt)
{
    return opt.has_value() ? opt->c_str() : nullptr;
}

inline bool isAllDigits(const std::string_view s)
{
    return std::all_of(begin(s),
                       end(s),
                       [](const auto c)
                       {
                           return std::isdigit(c);
                       });
}

storagestatus_t getStorageStatusFromString(const std::string& storageStateStr);

/**
 * @brief Returns if path is in file system case insensitive
 *
 * The directory must not be empty in order to validate whether case-insensitive access (uppercase
 * or lowercase naming) is supported. If it can't be checked, it returns std::nullopt
 */
std::optional<bool> isCaseInsensitive(const LocalPath& path, FileSystemAccess* fsaccess);

template<typename E>
constexpr std::underlying_type_t<E> getEnumValue(E e)
{
    static_assert(std::is_enum_v<E>, "E must be an enum");
    return static_cast<std::underlying_type_t<E>>(e);
}

PitagPurpose pitagPurposeFromChar(char c);
PitagTrigger pitagTriggerFromChar(char c);
PitagNodeType pitagNodeTypeFromChar(char c);
PitagTarget pitagTargetFromChar(char c);
PitagImportSource pitagImportSourceFromChar(char c);
std::string pitagToString(const Pitag& pitag);
std::optional<Pitag> pitagFromString(const std::string& pitagString);

} // namespace mega

#endif // MEGA_UTILS_H
