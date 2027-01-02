/**
 * @file tests/unit/audio_transport_test_helper.h
 * @brief Shared fixtures for audio packet capacity tests.
 */
#pragma once

// standard includes
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <vector>

// local includes
#include <src/audio.h>
#include <src/crypto.h>
#include <src/rtsp.h>
#include <src/stream.h>

namespace audio_transport_test {

/**
 * @brief Write an audio packet into a destination with a fixed capacity.
 */
struct packet_writer {
  /**
   * @brief Initialize the destination with a sentinel byte pattern.
   * @param capacity Destination capacity in bytes.
   */
  explicit packet_writer(const std::size_t capacity):
    destination(capacity, 0xA5),
    cipher(key, true) {}

  /**
   * @brief Check whether the destination still contains its initial sentinel pattern.
   * @param value Expected byte value.
   * @return True when every destination byte matches the value.
   */
  bool is_filled_with(const std::uint8_t value) const {
    return std::all_of(destination.begin(), destination.end(), [value](const std::uint8_t byte) {
      return byte == value;
    });
  }

  /**
   * @brief Encode an audio packet into the destination.
   * @param encrypted Whether the packet must be encrypted.
   * @param plaintext Audio payload to encode.
   * @param capacity Capacity available to the transport writer.
   * @return Number of bytes written, or a negative value when capacity is insufficient.
   */
  int encode(const bool encrypted, const audio::buffer_t &plaintext, const std::size_t capacity) {
    return stream::encode_audio(
      encrypted,
      plaintext,
      destination.data(),
      capacity,
      iv,
      cipher
    );
  }

  std::vector<std::uint8_t> destination;  ///< Fixed-capacity output buffer.
  crypto::aes_t key = crypto::aes_t(16, 0);  ///< AES key used by the test cipher.
  crypto::aes_t iv = crypto::aes_t(16, 0);  ///< Initialization vector used by the test cipher.
  crypto::cipher::cbc_t cipher;  ///< CBC cipher used by the audio transport writer.
};

/**
 * @brief Run a test callback with maximum-size audio payloads, encrypted and unencrypted.
 * @param test Callback receiving the encryption mode, required capacity, payload, and writer.
 */
template<typename Test>
void for_each_maximum_packet_case(Test &&test) {
  constexpr std::size_t plaintext_size = audio::MAX_DOLBY_PACKET_SIZE;
  constexpr auto encrypted_size = crypto::cipher::round_to_pkcs7_padded(plaintext_size);
  const audio::buffer_t plaintext(plaintext_size, 0x5A);

  for (const bool encrypted : {false, true}) {
    const auto required_capacity = encrypted ? encrypted_size : plaintext_size;
    packet_writer writer(required_capacity);
    test(encrypted, required_capacity, plaintext, writer);
  }
}

}  // namespace audio_transport_test
