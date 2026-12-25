#pragma once

#include <memory>
#include <string>
#include <string_view>

// Files the web server sends on every page load, gzip'd once per version of
// the file: the page is 3.5 MB as it is, 1.1 MB gzip'd. Made by a thread of
// its own (the uWS loop must not stand still for it: ~0.3 s on a Pi 4), so
// until it is ready the file goes out as it is. Any thread.
namespace gzcache {

// Accept-Encoding names gzip (and not with q=0)
bool accepted(std::string_view accept_encoding);

// size + time of a file, "" when it can't be read
std::string version_of(const std::string& path);

// the gzip'd bytes of that version, or nullptr
std::shared_ptr<const std::string> find(const std::string& key, const std::string& version);

// have `body` (that version of key) gzip'd; a second call while it is being made does nothing
void make(const std::string& key, const std::string& version, std::string body);

} // namespace gzcache
