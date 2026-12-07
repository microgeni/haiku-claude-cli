// app_identity.cpp — see app_identity.h.
#include "app_identity.h"

#include <AppFileInfo.h>
#include <File.h>
#include <image.h>
#include <Mime.h>

namespace identity {

const char* const kProductSignature = "application/x-vnd.Microgeni-claude-gui";

const std::string& AppSignature()
{
	// Resolved once, before the BApplication exists (its constructor
	// needs it), so this reads the file directly rather than asking the
	// roster. Function-local static: initialised thread-safely.
	static const std::string signature = [] {
		image_info info;
		int32 cookie = 0;
		while (get_next_image_info(B_CURRENT_TEAM, &cookie, &info) == B_OK) {
			if (info.type != B_APP_IMAGE) continue;
			BFile file(info.name, B_READ_ONLY);
			BAppFileInfo appInfo(&file);
			char sig[B_MIME_TYPE_LENGTH] = {};
			if (appInfo.InitCheck() == B_OK
			    && appInfo.GetSignature(sig) == B_OK && sig[0] != '\0')
				return std::string(sig);
			break;
		}
		return std::string(kProductSignature);
	}();
	return signature;
}

bool IsDevBuild()
{
	return AppSignature() != kProductSignature;
}

std::string AppName()
{
	return IsDevBuild() ? "Claude (dev)" : "Claude";
}

}  // namespace identity
