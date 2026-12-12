/// @file IpcProtocol.cpp
/// @brief IPC wire protocol framing implementation.

#include "IpcProtocol.h"

#include <QCborValue>

namespace eMule::Ipc {

// ---------------------------------------------------------------------------
// encodeFrame
// ---------------------------------------------------------------------------

QByteArray encodeFrame(const QByteArray& cborPayload)
{
    QByteArray frame;
    frame.reserve(FrameHeaderSize + cborPayload.size());

    // Write big-endian uint32 length prefix
    const auto len = static_cast<uint32_t>(cborPayload.size());
    uint8_t header[FrameHeaderSize];
    qToBigEndian(len, header);
    frame.append(reinterpret_cast<const char*>(header), FrameHeaderSize);

    frame.append(cborPayload);
    return frame;
}

QByteArray encodeFrame(const QCborArray& message)
{
    return encodeFrame(message.toCborValue().toCbor());
}

// ---------------------------------------------------------------------------
// decodeFrame / tryDecodeFrame
// ---------------------------------------------------------------------------

FrameDecodeOutcome decodeFrame(const QByteArray& buffer)
{
    if (buffer.size() < FrameHeaderSize)
        return {FrameDecodeStatus::Incomplete, {}, {}};

    // Read big-endian uint32 payload length
    const auto payloadLen = qFromBigEndian<uint32_t>(
        reinterpret_cast<const uint8_t*>(buffer.constData()));

    if (payloadLen > MaxPayloadSize) {
        return {
            FrameDecodeStatus::ProtocolError,
            {},
            QStringLiteral("Oversized frame: %1 bytes").arg(payloadLen),
        };
    }

    const int totalLen = FrameHeaderSize + static_cast<int>(payloadLen);
    if (buffer.size() < totalLen)
        return {FrameDecodeStatus::Incomplete, {}, {}};

    // Extract and decode CBOR payload
    // was: mid(), a copy of up to 16 MiB. QCborValue takes its own copies of the strings.
    const QByteArray payload = QByteArray::fromRawData(buffer.constData() + FrameHeaderSize,
                                                       static_cast<qsizetype>(payloadLen));
    QCborParserError parseError{};
    QCborValue value = QCborValue::fromCbor(payload, &parseError);

    if (parseError.error != QCborError::NoError) {
        return {
            FrameDecodeStatus::ProtocolError,
            {},
            QStringLiteral("Invalid CBOR payload: %1").arg(parseError.errorString()),
        };
    }

    if (!value.isArray()) {
        return {
            FrameDecodeStatus::ProtocolError,
            {},
            QStringLiteral("Invalid IPC frame: CBOR payload is not an array"),
        };
    }

    return {FrameDecodeStatus::Ok, DecodeResult{value.toArray(), totalLen}, {}};
}

std::optional<DecodeResult> tryDecodeFrame(const QByteArray& buffer)
{
    auto outcome = decodeFrame(buffer);
    if (outcome.status == FrameDecodeStatus::Ok)
        return std::move(outcome.result);
    return std::nullopt;
}

} // namespace eMule::Ipc
