#include "tscore/PacketSource.h"

#include "tscore/TsReader.h"

#include <cstdio>
#include <filesystem>
#include <system_error>
#include <vector>

namespace tse {

WriteResult writeFile(PacketSource &source, const std::string &path, const std::function<void(double)> &progress, const std::atomic<bool> *cancel)
{
    WriteResult result;
    const std::string temporary = path + ".part";
    const auto native = [](const std::string &s) { return std::filesystem::path(std::u8string(s.begin(), s.end())); };
    std::FILE *file = openFile(temporary, "wb");
    if (!file) {
        result.error = "Cannot write " + temporary;
        return result;
    }
    std::vector<std::uint8_t> buffer;
    constexpr std::size_t kBlock = 188 * 8192;
    buffer.reserve(kBlock);
    const Ticks duration = source.duration();
    bool ok = true;
    auto flush = [&] {
        ok = ok && std::fwrite(buffer.data(), 1, buffer.size(), file) == buffer.size();
        buffer.clear();
    };
    TimedPacket packet;
    while (ok && source.next(packet)) {
        buffer.insert(buffer.end(), packet.data.begin(), packet.data.end());
        ++result.packets;
        result.duration = packet.time;
        if (buffer.size() >= kBlock) {
            flush();
            if (cancel && cancel->load(std::memory_order_relaxed)) {
                result.cancelled = true;
                break;
            }
            if (progress && duration > 0)
                progress(std::min(1.0, static_cast<double>(packet.time) / static_cast<double>(duration)));
        }
    }
    if (ok && !result.cancelled)
        flush();
    ok = std::fclose(file) == 0 && ok;
    result.late = source.status().late;
    result.maxLate = source.status().maxLate;
    if (!ok)
        result.error = "Error while writing " + path + "; is the disk full?";
    else if (!source.error().empty())
        result.error = source.error();
    std::error_code ec;
    if (result.error.empty() && !result.cancelled) {
        std::filesystem::rename(native(temporary), native(path), ec);
        if (ec)
            result.error = "Cannot replace " + path + ": " + ec.message();
    }
    result.ok = result.error.empty() && !result.cancelled;
    if (!result.ok)
        std::filesystem::remove(native(temporary), ec);
    return result;
}

} // namespace tse
