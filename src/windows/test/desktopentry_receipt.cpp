#include <windows.h>
#include <shellapi.h>

#include <filesystem>
#include <fstream>
#include <string>

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
	int count = 0;
	auto args = CommandLineToArgvW(GetCommandLineW(), &count);
	if (args == nullptr) return 1;
	if (count != 4) {
		LocalFree(args);
		return 2;
	}

	auto executable = std::wstring(32768, L'\0');
	auto cwd = std::wstring(32768, L'\0');
	auto environment = std::wstring(128, L'\0');
	executable.resize(GetModuleFileNameW(nullptr, executable.data(), DWORD(executable.size())));
	cwd.resize(GetCurrentDirectoryW(DWORD(cwd.size()), cwd.data()));
	environment.resize(GetEnvironmentVariableW(
	    L"QS_TEST_SHORTCUT_ENVIRONMENT", environment.data(), DWORD(environment.size())
	));
	const auto receipt = executable + L'\n' + cwd + L'\n' + args[2] + L'\n' + args[3]
	    + L'\n' + environment + L'\n';
	auto output = std::ofstream(std::filesystem::path(args[1]), std::ios::binary | std::ios::app);
	LocalFree(args);
	output.write(reinterpret_cast<const char*>(receipt.data()), receipt.size() * sizeof(wchar_t));
	output.flush();
	return output ? 0 : 3;
}
