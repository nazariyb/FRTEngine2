#include "Graphics/Render/RHI/NvrhiMessages.h"

#include <utility>

#include "Containers/String.h"
#include "Log/Log.h"


namespace frt::graphics::rhi
{
void CNvrhiMessageCallback::message (nvrhi::MessageSeverity Severity, const char* MessageText)
{
	const char* severity = "error";
	log::ELevel level = log::ELevel::Error;
	switch (Severity)
	{
		case nvrhi::MessageSeverity::Info:
			severity = "info";
			level = log::ELevel::Verbose;
			break;
		case nvrhi::MessageSeverity::Warning:
			severity = "warning";
			level = log::ELevel::Warning;
			break;
		case nvrhi::MessageSeverity::Error: break;
		case nvrhi::MessageSeverity::Fatal: severity = "fatal"; break;
		default: break;   // a severity nvrhi does not have today is reported as an error, never dropped
	}
	if (!log::IsEnabled("nvrhi", level))
	{
		return;
	}
	try
	{
		// One line per message: a line break inside the text would end the line PortGate reads.
		FString text(MessageText ? MessageText : "");
		for (char& c : text)
		{
			if (c == '\r' || c == '\n')
			{
				c = ' ';
			}
		}
		text = std::move(text).TrimEnd();
		log::Write("nvrhi", level, FString::Format("{}: {}", severity, text));
	}
	catch (...)
	{
		// Nothing may unwind into nvrhi: a message that cannot be formatted is dropped.
	}
}
}
