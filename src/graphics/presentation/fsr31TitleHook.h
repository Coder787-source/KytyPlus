#pragma once
#include "graphics/presentation/fsr31GuestMailbox.h"
#include <optional>
namespace Libs::Graphics {
class CommandScheduler;
class BufferCache;
class Image;
struct ImageInfo;
// Opt-in title-specific descriptor observation; no game memory writes.
void FsrTitleObserveImage(CommandScheduler&, uint64_t shader, uint32_t resource, const Image&);
void FsrTitleObserveBuffer(CommandScheduler&, BufferCache&, uint64_t shader, uint32_t resource,
                           uint64_t address, uint64_t bytes, bool written);
std::optional<KytyFsr31Guest::Mailbox> FsrTitleTakeFrame(CommandScheduler&, const ImageInfo&);
}
