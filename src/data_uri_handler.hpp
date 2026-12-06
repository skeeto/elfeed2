#ifndef ELFEED_DATA_URI_HANDLER_HPP
#define ELFEED_DATA_URI_HANDLER_HPP

#include <wx/filesys.h>

#include <string>

// wxHtmlWindow resolves <img src> through wxFileSystem. wxWidgets 3.2
// ships no built-in handler for the "data:" scheme, so inlined images
// would silently drop. Register this handler once at app startup
// (wxFileSystem::AddHandler) to make data-URIs work.
class DataURIHandler : public wxFileSystemHandler {
public:
    bool CanOpen(const wxString &location) override;
    wxFSFile *OpenFile(wxFileSystem &fs, const wxString &location) override;
};

// Decode a data: URI's payload, base64 or percent-encoded, into
// `bytes`. False if it isn't one or decodes to nothing.
bool decode_data_uri(const std::string &uri, std::string &bytes);

#endif
