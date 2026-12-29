#pragma once

#include <cstddef>
#include <optional>
#include <span>
#include <vector>

#include "consensus/types.hpp"

namespace rme::io {

// 1 was the layout without incarnations; a peer still speaking it is disconnected, not misread.
inline constexpr std::uint16_t kRaftFrame = 2;

// The sender's id, which every layout starts with, so a peer that speaks another one can be named.
[[nodiscard]] std::optional<consensus::NodeId> message_sender(std::span<const std::byte> bytes);

// Appends the message in a little-endian layout to out.
void encode_message(const consensus::Message& message, std::vector<std::byte>& out);

// Rejects anything that is not exactly one well-formed message, since the bytes come off the
// network.
[[nodiscard]] std::optional<consensus::Message> decode_message(std::span<const std::byte> bytes);

}  // namespace rme::io
