#include "data_uri_handler.hpp"

#include <wx/base64.h>
#include <wx/datetime.h>
#include <wx/mstream.h>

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

bool DataURIHandler::CanOpen(const wxString &location)
{
    return GetProtocol(location) == "data";
}

wxFSFile *DataURIHandler::OpenFile(wxFileSystem & /*fs*/,
                                   const wxString &location)
{
    // Parsed by hand: wxURI mis-decodes base64 payloads.
    if (!location.StartsWith("data:")) return nullptr;
    wxString rest = location.AfterFirst(':');

    int comma = rest.Find(',');
    if (comma == wxNOT_FOUND) return nullptr;
    wxString prefix = rest.Left(comma);          // e.g. "image/png;base64"
    wxString payload = rest.Mid(comma + 1);

    wxString mime = prefix.BeforeFirst(';');
    if (mime.empty()) mime = "text/plain";       // RFC 2397 default

    // Decode the payload. wxMemoryBuffer owns the bytes; wxFSFile
    // wraps a wxMemoryInputStream over a copy. The stream takes
    // ownership of its backing buffer, so we pass a fresh allocation.
    void *buf = nullptr;
    size_t len = 0;
    bool ok = false;

    if (prefix.Lower().Contains(";base64")) {
        // Strict mode rejects the whole payload over one line break.
        wxMemoryBuffer decoded =
            wxBase64Decode(payload, wxBase64DecodeMode_SkipWS);
        len = decoded.GetDataLen();
        if (len > 0) {
            buf = malloc(len);
            if (buf) {
                memcpy(buf, decoded.GetData(), len);
                ok = true;
            }
        }
    } else {
        // By hand, because wxURI::Unescape goes through FromUTF8, which
        // returns nothing for escaped bytes that aren't valid UTF-8.
        // Literal characters are kept as their UTF-8 bytes.
        wxScopedCharBuffer utf8 = payload.utf8_str();
        const char *p = utf8.data();
        size_t n = utf8.length();
        buf = malloc(n ? n : 1);
        if (buf) {
            unsigned char *out = (unsigned char *)buf;
            for (size_t i = 0; i < n; i++) {
                int hi, lo;
                if (p[i] == '%' && i + 2 < n &&
                    (hi = hex_value(p[i + 1])) >= 0 &&
                    (lo = hex_value(p[i + 2])) >= 0) {
                    out[len++] = (unsigned char)(hi << 4 | lo);
                    i += 2;
                } else {
                    out[len++] = (unsigned char)p[i];
                }
            }
            ok = len > 0;
        }
    }

    if (!ok) {
        free(buf);
        return nullptr;
    }

    // wxMemoryInputStream in "read from existing buffer" mode doesn't
    // own the buffer, so we need a wrapper that frees it on destroy.
    // Easiest: copy into a member wxMemoryInputStream constructed from
    // a wxMemoryOutputStream. But a simpler path: use wxMemoryFSFile
    // semantics — construct the stream over our malloc'd buffer and
    // let it leak until wxFSFile is destroyed. That's still a leak;
    // instead, use wxMemoryInputStream's ctor that takes ownership.
    //
    // Actually wxMemoryInputStream has no take-ownership ctor. Work
    // around by subclassing to free the buffer in the destructor.
    class OwningMemoryStream : public wxMemoryInputStream {
    public:
        OwningMemoryStream(void *data, size_t len)
            : wxMemoryInputStream(data, len), data_(data) {}
        ~OwningMemoryStream() override { free(data_); }
    private:
        void *data_;
    };

    auto *stream = new OwningMemoryStream(buf, len);
    return new wxFSFile(stream, location, mime, wxEmptyString,
                        wxDateTime::Now());
}
