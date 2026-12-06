#include "data_uri_handler.hpp"

#include <wx/base64.h>
#include <wx/datetime.h>
#include <wx/mstream.h>

#include <cctype>
#include <cstdlib>
#include <cstring>

// RFC 2397 data URI:
//
//     data:[<mime>][;base64],<payload>
//
// image_cache produces clean base64, but feeds write their own: line-
// wrapped base64, or percent-encoded payloads (mostly SVG). Bytes that
// aren't part of a %XX escape pass through literally, as in browsers.

namespace {

int hex_value(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

} // namespace

// Shared with image_cache, which measures every feed-written data:
// image before the preview may load it: if the two decoders disagreed,
// a payload only this one accepts would reach wx unmeasured.
bool decode_data_uri(const std::string &uri, std::string &bytes)
{
    if (uri.size() < 5) return false;
    for (size_t i = 0; i < 5; i++)
        if (std::tolower((unsigned char)uri[i]) != "data:"[i]) return false;
    size_t comma = uri.find(',', 5);
    if (comma == std::string::npos) return false;
    std::string prefix = uri.substr(5, comma - 5);  // e.g. "image/png;base64"
    for (char &c : prefix) c = (char)std::tolower((unsigned char)c);
    const char *p = uri.data() + comma + 1;
    size_t n = uri.size() - comma - 1;

    bytes.clear();
    if (prefix.find(";base64") != std::string::npos) {
        // Strict mode rejects the whole payload over one line break.
        wxMemoryBuffer buf = wxBase64Decode(p, n, wxBase64DecodeMode_SkipWS);
        bytes.assign((const char *)buf.GetData(), buf.GetDataLen());
    } else {
        // By hand, because wxURI::Unescape goes through FromUTF8, which
        // returns nothing for escaped bytes that aren't valid UTF-8.
        bytes.reserve(n);
        for (size_t i = 0; i < n; i++) {
            int hi, lo;
            if (p[i] == '%' && i + 2 < n &&
                (hi = hex_value(p[i + 1])) >= 0 &&
                (lo = hex_value(p[i + 2])) >= 0) {
                bytes += (char)(hi << 4 | lo);
                i += 2;
            } else {
                bytes += p[i];
            }
        }
    }
    return !bytes.empty();
}

bool DataURIHandler::CanOpen(const wxString &location)
{
    return GetProtocol(location) == "data";
}

wxFSFile *DataURIHandler::OpenFile(wxFileSystem & /*fs*/,
                                   const wxString &location)
{
    // Parsed by hand: wxURI mis-decodes base64 payloads. Literal
    // characters are kept as their UTF-8 bytes.
    std::string bytes;
    if (!decode_data_uri(location.utf8_string(), bytes)) return nullptr;

    wxString mime = location.AfterFirst(':').BeforeFirst(',')
                            .BeforeFirst(';');
    if (mime.empty()) mime = "text/plain";       // RFC 2397 default

    // wxMemoryInputStream can't take ownership of a buffer, so this
    // one frees its copy when wxFSFile destroys it.
    class OwningMemoryStream : public wxMemoryInputStream {
    public:
        OwningMemoryStream(void *data, size_t len)
            : wxMemoryInputStream(data, len), data_(data) {}
        ~OwningMemoryStream() override { free(data_); }
    private:
        void *data_;
    };

    void *buf = malloc(bytes.size());
    if (!buf) return nullptr;
    memcpy(buf, bytes.data(), bytes.size());
    auto *stream = new OwningMemoryStream(buf, bytes.size());
    return new wxFSFile(stream, location, mime, wxEmptyString,
                        wxDateTime::Now());
}
