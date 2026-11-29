#pragma once

#include <juce_core/juce_core.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <locale>
#include <sstream>
#include <string>
#if JUCE_WINDOWS
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace safeio {

// Locale-independent strict finite double parser (immune to LC_NUMERIC comma decimal separators).
inline bool parseFiniteDoubleC (const juce::String& raw, double& outVal) {
    const std::string s = raw.trim().toStdString();
    if (s.empty())
        return false;
    std::istringstream iss (s);
    iss.imbue (std::locale::classic());
    double parsed = 0.0;
    char trailing = '\0';
    if (! (iss >> parsed) || (iss >> trailing) || ! std::isfinite (parsed))
        return false;
    outVal = parsed;
    return true;
}

inline double parseFiniteDoubleAttr (const juce::XmlElement& elem, const char* attrName,
                                     double fallback, double minVal, double maxVal) {
    if (! elem.hasAttribute (attrName))
        return fallback;
    double parsed = fallback;
    if (! parseFiniteDoubleC (elem.getStringAttribute (attrName), parsed))
        return fallback;
    return std::clamp (parsed, minVal, maxVal);
}

inline double safeFiniteClamp (double val, double minVal, double maxVal, double fallback) noexcept {
    return std::isfinite (val) ? std::clamp (val, minVal, maxVal) : fallback;
}

inline float safeFiniteClampFloat (float val, float minVal, float maxVal, float fallback) noexcept {
    return std::isfinite (val) ? std::clamp (val, minVal, maxVal) : fallback;
}

inline bool isWindowsReservedDeviceName (const juce::String& name) {
    const auto base = name.upToFirstOccurrenceOf (".", false, false).trim().toUpperCase();
    if (base == "CON" || base == "PRN" || base == "AUX" || base == "NUL")
        return true;
    if (base.length() == 4) {
        const auto prefix = base.substring (0, 3);
        const auto digit = base[3];
        if ((prefix == "COM" || prefix == "LPT") && digit >= '1' && digit <= '9')
            return true;
    }
    return false;
}

// Sanitizes a user display name into a cross-platform safe single path segment (no traversal, ~, trailing dots, or Windows device names).
inline juce::String sanitizePathSegment (const juce::String& raw, const juce::String& fallback) {
    juce::String s = juce::File::createLegalFileName (raw.trim());
    s = s.replaceCharacters ("~:/\\*?\"<>|", "          ").trim();
    s = s.trimCharactersAtStart (". ").trimCharactersAtEnd (". ");
    if (s.isEmpty() || s == "." || s == ".." || isWindowsReservedDeviceName (s))
        return fallback;
    return s.substring (0, 64);
}

inline juce::File safeChildFolder (const juce::File& parent, const juce::String& rawName, const juce::String& fallback) {
    const auto safeName = sanitizePathSegment (rawName, fallback);
    const auto candidate = parent.getChildFile (safeName);
    if (! candidate.isAChildOf (parent))
        return parent.getChildFile (fallback);
    return candidate;
}

// Strict atomic UTF-8 write: writes exact bytes to a sibling temp file, flushes, verifies byte count & stream status,
// and atomically replaces the target. Leaves the existing target untouched on disk-full or I/O failure.
inline bool atomicWriteText (const juce::File& destination, const juce::String& utf8Text) {
    if (destination.isDirectory())
        return false;
    const auto parent = destination.getParentDirectory();
    if (parent.createDirectory().failed())
        return false;

    const auto rawBytes = utf8Text.toRawUTF8();
    const size_t byteLen = std::strlen (rawBytes);
    const auto tmpFile = destination.getSiblingFile (destination.getFileName() + ".tmp." + juce::Uuid().toString());
    bool wroteOk = false;
    {
        juce::FileOutputStream stream (tmpFile);
        if (stream.openedOk()
            && stream.setPosition (0)
            && ! stream.truncate().failed()) {
            const bool written = (byteLen == 0) || stream.write (rawBytes, byteLen);
            if (written) {
                stream.flush();
                wroteOk = ! stream.getStatus().failed();
            }
        }
    }
    if (! wroteOk || ! tmpFile.existsAsFile() || static_cast<size_t> (tmpFile.getSize()) != byteLen) {
        tmpFile.deleteFile();
        return false;
    }

    bool movedOk = false;
#if JUCE_WINDOWS
    movedOk = ::MoveFileExW (tmpFile.getFullPathName().toWideCharPointer(),
                             destination.getFullPathName().toWideCharPointer(),
                             MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
#else
    movedOk = (std::rename (tmpFile.getFullPathName().toRawUTF8(),
                            destination.getFullPathName().toRawUTF8()) == 0);
#endif
    if (! movedOk) {
        tmpFile.deleteFile();
        return false;
    }
    return destination.existsAsFile() && static_cast<size_t> (destination.getSize()) == byteLen;
}

inline uint64_t fnv1a64 (const std::string& data) noexcept {
    uint64_t h = 14695981039346656037ull;
    for (unsigned char c : data) {
        h ^= static_cast<uint64_t> (c);
        h *= 1099511628211ull;
    }
    return h;
}

} // namespace safeio
