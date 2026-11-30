#pragma once

#include <qbytearray.h>
#include <qlist.h>
#include <qstring.h>
#include <qt_windows.h>

namespace qs::windows::sys {

struct RegistryValue {
	QString name;
	QString stringValue;
};

// Kept inline so the standalone input settings fixture needs no extra object.
inline bool readRegistryDword(HKEY root, const wchar_t* subkey, const wchar_t* name, DWORD& out) {
	HKEY key = nullptr;
	if (RegOpenKeyExW(root, subkey, 0, KEY_READ, &key) != ERROR_SUCCESS) return false;
	DWORD value = 0;
	DWORD size = sizeof(value);
	DWORD type = 0;
	auto ok = RegQueryValueExW(key, name, nullptr, &type, reinterpret_cast<BYTE*>(&value), &size);
	RegCloseKey(key);
	if (ok != ERROR_SUCCESS || type != REG_DWORD) return false;
	out = value;
	return true;
}

inline bool writeRegistryDword(HKEY root, const wchar_t* subkey, const wchar_t* name, DWORD value) {
	HKEY key = nullptr;
	if (RegCreateKeyExW(root, subkey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr)
	    != ERROR_SUCCESS)
	{
		return false;
	}

	auto ok =
	    RegSetValueExW(key, name, 0, REG_DWORD, reinterpret_cast<const BYTE*>(&value), sizeof(value));

	RegCloseKey(key);
	return ok == ERROR_SUCCESS;
}

QString readRegistryString(HKEY root, const wchar_t* subkey, const wchar_t* name, REGSAM extraFlags = 0);
QByteArray readRegistryBinary(HKEY root, const wchar_t* subkey, const wchar_t* name, REGSAM extraFlags = 0);
bool writeRegistryString(
    HKEY root,
    const wchar_t* subkey,
    const wchar_t* name,
    const QString& value,
    REGSAM extraFlags = 0
);
bool writeRegistryBinary(
    HKEY root,
    const wchar_t* subkey,
    const wchar_t* name,
    const QByteArray& data,
    REGSAM extraFlags = 0
);
bool deleteRegistryValue(HKEY root, const wchar_t* subkey, const wchar_t* name, REGSAM extraFlags = 0);
QList<RegistryValue>
enumerateRegistryStrings(HKEY root, const wchar_t* subkey, REGSAM extraFlags = 0);

} // namespace qs::windows::sys
