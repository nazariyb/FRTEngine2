#pragma once

#include <nvrhi/nvrhi.h>

#include "Core.h"


namespace frt::graphics::rhi
{
/**
 * nvrhi's messages, its validation layer's among them, routed to the log (brief N3): a warning
 * becomes "[nvrhi] warning: <text>", an error "[nvrhi] error: <text>" and a fatal message
 * "[nvrhi] fatal: <text>", which PortGate judges like the D3D12 debug layer's lines. Info goes to
 * the verbose level, as "[nvrhi] info: <text>": its text may hold the word "error", and any
 * [nvrhi] line that does fails the gate. Nothing is filtered. A line break inside a message
 * becomes a space, so each message stays one line of the log.
 *
 * nvrhi calls back on whichever thread made the call that raised a message. The callback keeps no
 * state and the log locks for each line, so any thread may call it; it never throws into nvrhi.
 * It must outlive every nvrhi device that reports to it (the backend declares it before its
 * device).
 */
class CNvrhiMessageCallback final : public nvrhi::IMessageCallback
{
public:
	CNvrhiMessageCallback () = default;

	virtual void message (nvrhi::MessageSeverity Severity, const char* MessageText) override;
};
}
