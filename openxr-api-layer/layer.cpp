// MIT License
//
// Copyright (c) 2026 Michael Ledour
//
// Based on https://github.com/mbucchia/OpenXR-Layer-Template.
// Copyright(c) 2022-2023 Matthieu Bucchianeri
//
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this softwareand associated documentation files(the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and /or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions :
//
// The above copyright noticeand this permission notice shall be included in all
// copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
// SOFTWARE.

#include "pch.h"

#include "layer.h"
#include <log.h>
#include <util.h>
#include <utils/crop_math.h>
#include <utils/helmet_config_parser.h>
#include <utils/helmet_overlay.h>
#include <utils/name_utils.h>
#include <utils/settings_help_text.h>

#include <rapidjson/document.h>
#include <array>
#include <cstring>
#include <type_traits>
#include <rapidjson/error/en.h>

namespace openxr_api_layer {

    using namespace log;

    // Live-edit watcher poll interval. Default 1 s in production; the
    // integration tests shorten it to ~50 ms via setLiveEditPollIntervalForTesting
    // so they don't have to sleep a full second per assertion. The watcher
    // re-reads this on every wait_for tick so a mid-run change takes effect
    // on the next iteration.
    static std::atomic<int64_t> g_liveEditPollIntervalMs{1000};

    void setLiveEditPollIntervalForTesting(std::chrono::milliseconds interval) {
        const int64_t ms = interval.count() > 0 ? interval.count() : 1;
        g_liveEditPollIntervalMs.store(ms, std::memory_order_relaxed);
    }

    std::chrono::milliseconds getLiveEditPollInterval() {
        return std::chrono::milliseconds(g_liveEditPollIntervalMs.load(std::memory_order_relaxed));
    }

    // Our API layer implement these extensions, and their specified version.
    const std::vector<std::pair<std::string, uint32_t>> advertisedExtensions = {};

    // Initialize these vectors with arrays of extensions to block and implicitly request for the instance.
    const std::vector<std::string> blockedExtensions = {};
    const std::vector<std::string> implicitExtensions = {};

    // CropConfig, clampFactor, scaleSwapchainExtents, and narrowFov live in
    // <utils/crop_math.h> so they can be unit-tested from a standalone binary
    // without linking the layer DLL. (computeCroppedImageRect also lives there
    // for now — unused by the layer since we moved to single-application, but
    // kept as a reusable helper and covered by tests.)

    // Reads an optional float field from a rapidjson object. Returns defaultVal if
    // the field is absent or not a number. Accepts both integer and floating JSON numbers.
    static float readJsonFloat(const rapidjson::Value& obj, const char* key, float defaultVal) {
        if (!obj.HasMember(key)) return defaultVal;
        const auto& v = obj[key];
        if (v.IsFloat() || v.IsDouble() || v.IsInt() || v.IsUint()) {
            return static_cast<float>(v.GetDouble());
        }
        Log(fmt::format("settings.json: \"{}\" is not a number, using default {}\n", key, defaultVal));
        return defaultVal;
    }

    static bool readJsonBool(const rapidjson::Value& obj, const char* key, bool defaultVal) {
        if (!obj.HasMember(key)) return defaultVal;
        const auto& v = obj[key];
        if (v.IsBool()) return v.GetBool();
        Log(fmt::format("settings.json: \"{}\" is not a bool, using default {}\n", key, defaultVal));
        return defaultVal;
    }

    // sanitizeForFilename and resolvePerAppConfigPath live in
    // <utils/name_utils.h> so the test binary can unit-test them without
    // linking layer.cpp.

    // Writes a minimal default settings.json-style file at outputPath. If
    // appName is empty, the file is treated as the global template that
    // seeds per-app files on first run. Otherwise the file is a per-app
    // file and the comment embeds the application name.
    static bool writeDefaultConfig(const std::filesystem::path& outputPath, const std::string& appName) {
        std::ofstream out(outputPath);
        if (!out) return false;
        // The output here MUST stay byte-for-byte aligned with
        // installer/default_settings.json, which the Inno Setup script
        // drops into %LOCALAPPDATA%\XR_APILAYER_MLEDOUR_fov_crop\settings.json
        // at install time. writeDefaultConfig() is the runtime fallback
        // for ZIP / dev installs where the installer never ran. If the
        // two ever drift, installer users and ZIP users get different
        // out-of-the-box defaults.
        out << "{\n";
        // Keep "_comment" SHORT and free of embedded quotes/newlines. It is
        // parsed as part of the config, so any editor that hard-wraps a long
        // line or re-saves in a non-UTF8 codepage can corrupt it and take the
        // whole file down with it. Full documentation lives in the sibling
        // settings.help.txt (see writeHelpFile), which is never parsed.
        if (appName.empty()) {
            out << "  \"_comment\": \"See settings.help.txt in this folder for "
                <<                "what each field does. Set enabled to true to activate the layer.\",\n";
        } else {
            out << "  \"_comment\": \"Per-app config for '"
                <<                openxr_api_layer::jsonEscape(appName)
                <<                "'. See settings.help.txt in this folder for documentation.\",\n";
        }
        out << "  \"enabled\": true,\n"
            << "  \"crop_left_percent\": 6,\n"
            << "  \"crop_right_percent\": 6,\n"
            << "  \"crop_top_percent\": 40,\n"
            << "  \"crop_bottom_percent\": 32,\n"
            << "  \"crop_left_right_percent\": 0,\n"
            << "  \"crop_right_left_percent\": 0,\n"
            << "  \"live_edit\": false,\n"
            << "  \"fancy_crop\": false,\n"
            << "  \"helmet_overlay\": {\n"
            << "    \"enabled\": true,\n"
            << "    \"image\": \"helmet-F1_medium.png\",\n"
            << "    \"distance_m\": 0.25,\n"
            << "    \"brightness\": 0.25,\n"
            << "    \"horizontal_fov_deg\": 115,\n"
            << "    \"vertical_offset_deg\": -8\n"
            << "  }\n"
            << "}\n";
        return out.good();
    }

    // Ensures settings.help.txt next to the config files is present AND current.
    // This is the human documentation for every field — deliberately kept OUT
    // of the parsed JSON (see the "_comment" note in writeDefaultConfig) so a
    // long, editor-mangle-prone prose blob can never corrupt the config and
    // take the layer offline.
    //
    // Unlike settings.json (user data — never clobbered), the help file is
    // generated documentation the user never edits, so a stale copy from an
    // older version is safe to overwrite. That keeps ZIP/dev installs' docs
    // current on upgrade, the same way the installer already refreshes its
    // copy via `ignoreversion`. We only WRITE when the content actually
    // differs, so steady-state launches do a single read and no write.
    //
    // The text is the single shared constant kSettingsHelpText
    // (utils/settings_help_text.h); the Inno installer ships a byte-identical
    // installer/settings.help.txt, and a unit test asserts the two match so
    // they cannot drift.
    static void ensureHelpFile(const std::filesystem::path& helpPath) {
        // Read the current on-disk copy (empty string if absent/unreadable).
        std::string current;
        {
            std::ifstream in(helpPath, std::ios::binary);
            if (in) {
                std::ostringstream ss;
                ss << in.rdbuf();
                current = ss.str();
            }
        }
        // Compare line-ending-insensitively: the installer ships this file and
        // git may check it out as CRLF, while we write LF. Comparing raw would
        // make us rewrite the installer's file on every launch just over
        // \r\n vs \n. Strip CRs so we only rewrite when the TEXT differs.
        const auto stripCr = [](const std::string& s) {
            std::string o;
            o.reserve(s.size());
            for (char c : s) if (c != '\r') o.push_back(c);
            return o;
        };
        if (stripCr(current) == stripCr(openxr_api_layer::kSettingsHelpText)) {
            return;  // already up to date
        }

        // Binary mode so our own writes stay LF and therefore stable across
        // launches (a text-mode write would emit CRLF on Windows and then
        // never compare equal to the LF constant → rewrite every launch).
        std::ofstream out(helpPath, std::ios::binary);
        if (!out) {
            Log(fmt::format("Could not write help file {}\n", helpPath.string()));
            return;
        }
        out << openxr_api_layer::kSettingsHelpText;
        if (out.good()) {
            Log(fmt::format("Wrote settings.help.txt ({}, {} bytes)\n",
                             current.empty() ? "created" : "refreshed stale copy",
                             sizeof(openxr_api_layer::kSettingsHelpText) - 1));
        }
    }

    // Creates the global settings.json template (if absent) so the user has
    // a single file to edit to change the defaults applied to future games,
    // and keeps the settings.help.txt documentation sidecar current.
    static void ensureTemplateConfig(const std::filesystem::path& configDir) {
        const std::filesystem::path templatePath = configDir / "settings.json";
        const std::filesystem::path helpPath = configDir / "settings.help.txt";

        std::error_code ec;
        std::filesystem::create_directories(configDir, ec);
        if (ec) {
            Log(fmt::format("Could not create config dir {}: {}\n",
                             configDir.string(), ec.message()));
            return;
        }

        // Documentation: refresh if missing or stale. NOT gated on an early
        // return, because a help file left by an older version must be updated
        // even when settings.json already exists. ensureHelpFile only writes
        // when the text actually changed, so the common case is a single read.
        ensureHelpFile(helpPath);

        // User config: create only if absent; NEVER overwrite the user's
        // tuning on upgrade. Missing fields degrade gracefully via per-field
        // defaults in loadConfig, so an old settings.json keeps working.
        if (std::filesystem::exists(templatePath)) return;
        try {
            if (writeDefaultConfig(templatePath, "")) {
                Log(fmt::format("Created template {}\n", templatePath.string()));
            }
        } catch (const std::exception& e) {
            Log(fmt::format("Could not create template {}: {}\n",
                             templatePath.string(), e.what()));
        }
    }

    // Ensures the user's writable helmets directory (under localAppData)
    // exists, so users have an obvious, admin-free place to drop their own
    // helmet PNGs. We deliberately do NOT copy the bundled PNGs into it: the
    // shipped helmet-F1_*.png set stays next to the DLL and is read directly
    // from there (see the overlay's resolution order), so an installer
    // upgrade of those files takes effect immediately without a stale user
    // copy shadowing it. Silent, best-effort — a failure here just means the
    // user has to create the folder themselves; the bundled PNGs still work.
    static void ensureUserHelmetsDir(const std::filesystem::path& userHelmetsDir) {
        std::error_code ec;
        std::filesystem::create_directories(userHelmetsDir, ec);
        if (ec) {
            Log(fmt::format("Could not create user helmets dir {}: {}\n",
                             userHelmetsDir.string(), ec.message()));
        }
    }

    // Path of the human-visible error marker written next to a settings file
    // that failed to load (e.g. uevr_acr_settings.PARSE_ERROR.txt).
    static std::filesystem::path parseErrorSidecarPath(const std::filesystem::path& configPath) {
        return configPath.parent_path() / (configPath.stem().string() + ".PARSE_ERROR.txt");
    }

    // Drops a plain-text marker next to a settings file the layer could not
    // parse, so the failure is visible in the folder instead of only in the
    // ETW/log stream the user never sees. Without this the layer silently
    // runs on built-in defaults (effectively disabled) with no on-disk clue.
    // `offset` is the byte position of the error, or std::string::npos if not
    // applicable. Best-effort: any write failure is swallowed.
    static void writeParseErrorSidecar(const std::filesystem::path& configPath,
                                       const std::string& reason,
                                       size_t offset,
                                       const std::string& fileContent) {
        try {
            std::ofstream out(parseErrorSidecarPath(configPath));
            if (!out) return;
            out << "The FOV-crop layer could not parse:\n"
                << "  " << configPath.filename().string() << "\n\n"
                << reason << "\n";
            if (offset != std::string::npos && offset <= fileContent.size()) {
                out << "Byte offset: " << offset << "\n";
                const size_t start = offset > 30 ? offset - 30 : 0;
                const size_t end = (offset + 30 < fileContent.size()) ? offset + 30 : fileContent.size();
                std::string snippet;
                for (size_t i = start; i < end; ++i) {
                    const unsigned char ch = static_cast<unsigned char>(fileContent[i]);
                    snippet.push_back((ch >= 0x20 && ch < 0x7F) ? static_cast<char>(ch) : '.');
                }
                out << "Near: ..." << snippet << "...\n";
            }
            out << "\nUntil this is fixed the layer runs with built-in defaults\n"
                   "(effectively disabled for this game). Fix the JSON - see\n"
                   "settings.help.txt - or delete the file to regenerate it.\n"
                   "This marker is safe to delete; the layer removes it once the\n"
                   "settings file parses again.\n";
        } catch (...) {
            // best-effort only; never let diagnostics crash the host
        }
    }

    // Removes a stale PARSE_ERROR marker once the settings file parses again.
    static void clearParseErrorSidecar(const std::filesystem::path& configPath) {
        std::error_code ec;
        std::filesystem::remove(parseErrorSidecarPath(configPath), ec);
    }

    // Loads the crop config from the exact path `configPath` (not a directory).
    // If the file does not exist and `appName` is non-empty, the file is
    // bootstrapped: a sibling "settings.json" in the same directory is copied
    // in if it exists, otherwise a defaults file is written.
    static CropConfig loadConfig(const std::filesystem::path& configPath, const std::string& appName) {
        CropConfig config;
        const std::string configPathStr = configPath.string();

        // Retire any stale PARSE_ERROR marker up front. Every exit path below
        // that does NOT re-write it (bootstrap failure, missing file, and the
        // clean-parse case) then correctly leaves no marker on disk — so the
        // sidecar exists iff THIS load attempt actually failed to parse.
        // Without this, a user who followed a marker's advice and deleted a
        // malformed file would still see the (now-lying) marker if bootstrap
        // then hit a transient error.
        clearParseErrorSidecar(configPath);

        // Bootstrap the per-app file the first time we see this application.
        if (!appName.empty() && !std::filesystem::exists(configPath)) {
            try {
                std::filesystem::create_directories(configPath.parent_path());
                const std::filesystem::path templatePath = configPath.parent_path() / "settings.json";
                if (std::filesystem::exists(templatePath) && templatePath != configPath) {
                    std::filesystem::copy_file(templatePath, configPath);
                    Log(fmt::format("Bootstrapped {} from settings.json template\n", configPathStr));
                } else if (writeDefaultConfig(configPath, appName)) {
                    Log(fmt::format("Bootstrapped {} with built-in defaults\n", configPathStr));
                } else {
                    Log(fmt::format("Could not create {}, falling back to defaults\n", configPathStr));
                    return config;
                }
            } catch (const std::exception& e) {
                Log(fmt::format("Error bootstrapping per-app config: {}, using defaults\n", e.what()));
                return config;
            }
        }

        Log(fmt::format("Looking for config at: {}\n", configPathStr));

        std::string fileContent;
        {
            std::ifstream file(configPathStr);
            if (!file.is_open()) {
                Log("Config file not found, using defaults\n");
                return config;
            }
            std::ostringstream ss;
            ss << file.rdbuf();
            fileContent = ss.str();
        }

        Log(fmt::format("Config file read OK ({} bytes)\n", fileContent.size()));

        rapidjson::Document doc;
        doc.Parse(fileContent.c_str(), fileContent.size());
        if (doc.HasParseError()) {
            const std::string msg = rapidjson::GetParseError_En(doc.GetParseError());
            Log(fmt::format("Config parse error at offset {}: {} — using defaults\n",
                             doc.GetErrorOffset(), msg));
            writeParseErrorSidecar(configPath,
                                   fmt::format("JSON parse error: {}", msg),
                                   doc.GetErrorOffset(), fileContent);
            return config;
        }
        if (!doc.IsObject()) {
            Log("Config root is not an object — using defaults\n");
            writeParseErrorSidecar(configPath,
                                   "The top-level JSON value is not an object "
                                   "(the file must start with '{' and end with '}').",
                                   std::string::npos, fileContent);
            return config;
        }

        // Parsed cleanly. The stale marker (if any) was already removed at the
        // top of this function; the parse-error paths above are the only ones
        // that (re-)create it.

        const bool enabled = readJsonBool(doc, "enabled", false);
        const float leftPct = readJsonFloat(doc, "crop_left_percent", 10.0f);
        const float rightPct = readJsonFloat(doc, "crop_right_percent", 10.0f);
        const float topPct = readJsonFloat(doc, "crop_top_percent", 15.0f);
        const float bottomPct = readJsonFloat(doc, "crop_bottom_percent", 20.0f);
        // Per-eye inner edges (binocular-overlap zone). Default to the
        // matching outer-edge percent if missing from the JSON: a config
        // file written before this feature shipped continues to produce a
        // symmetric per-eye crop identical to the old single-pair model
        // (left eye's inner = right outer percent, right eye's inner =
        // left outer percent).
        const float leftRightPct = readJsonFloat(doc, "crop_left_right_percent", rightPct);
        const float rightLeftPct = readJsonFloat(doc, "crop_right_left_percent", leftPct);
        const bool liveEdit = readJsonBool(doc, "live_edit", false);

        config.enabled = enabled;
        config.cropLeftFactor = clampFactor(leftPct);
        config.cropRightFactor = clampFactor(rightPct);
        config.cropLeftRightFactor = clampFactor(leftRightPct);
        config.cropRightLeftFactor = clampFactor(rightLeftPct);
        config.cropTopFactor = clampFactor(topPct);
        config.cropBottomFactor = clampFactor(bottomPct);
        config.liveEdit = liveEdit;
        config.fancyCrop = readJsonBool(doc, "fancy_crop", false);

        Log(fmt::format("Crop config: enabled={}, left={:.1f}, right={:.1f}, "
                         "left_right={:.1f}, right_left={:.1f}, "
                         "top={:.1f}, bottom={:.1f}, live_edit={}\n",
                         config.enabled, leftPct, rightPct,
                         leftRightPct, rightLeftPct,
                         topPct, bottomPct, config.liveEdit));

        return config;
    }

    // Loads the helmet_overlay block from the same settings.json that
    // loadConfig() reads. Reads the file then delegates the actual
    // JSON parsing + clamping to parseHelmetConfig (utils/
    // helmet_config_parser.h), which is unit-tested in isolation.
    // Silently returns defaults (disabled) if the file is missing or
    // unreadable; parseHelmetConfig handles the rest of the
    // robustness contract (malformed JSON, wrong types, missing
    // fields, out-of-range values).
    static HelmetOverlayConfig loadHelmetConfig(const std::filesystem::path& configPath) {
        std::string fileContent;
        {
            std::ifstream file(configPath.string());
            if (!file.is_open()) return HelmetOverlayConfig{};
            std::ostringstream ss;
            ss << file.rdbuf();
            fileContent = ss.str();
        }

        const HelmetOverlayConfig hc = openxr_api_layer::parseHelmetConfig(fileContent);

        if (hc.stereoEnabled) {
            Log(fmt::format(
                "Helmet overlay config: enabled={}, STEREO=true, distance={:.2f}m, "
                "fov={:.0f}°, v_offset={:+.1f}°, brightness={:.2f}, left={}, right={}\n",
                hc.enabled, hc.distance_m, hc.horizontal_fov_deg,
                hc.vertical_offset_deg, hc.brightness,
                hc.leftImageRelativePath, hc.rightImageRelativePath));
        } else {
            Log(fmt::format(
                "Helmet overlay config: enabled={}, STEREO=false, distance={:.2f}m, "
                "fov={:.0f}°, v_offset={:+.1f}°, brightness={:.2f}, image={}\n",
                hc.enabled, hc.distance_m, hc.horizontal_fov_deg,
                hc.vertical_offset_deg, hc.brightness, hc.imageRelativePath));
        }

        return hc;
    }

    // This class implements our API layer.
    class OpenXrLayer : public openxr_api_layer::OpenXrApi {
      public:
        OpenXrLayer() = default;

        // Stops and joins the live-edit watcher thread (if started) before
        // any base-class teardown runs. The watcher only ever touches
        // m_configFilePath / m_appName (set once before the thread starts)
        // and the m_pendingLiveEdit* members it owns under m_liveEditMutex,
        // so it's safe to keep it alive until destruction.
        ~OpenXrLayer() override {
            stopLiveEditWatcher();
        }

        // https://www.khronos.org/registry/OpenXR/specs/1.0/html/xrspec.html#xrGetInstanceProcAddr
        XrResult xrGetInstanceProcAddr(XrInstance instance, const char* name, PFN_xrVoidFunction* function) override {
            TraceLoggingWrite(g_traceProvider,
                              "xrGetInstanceProcAddr",
                              TLXArg(instance, "Instance"),
                              TLArg(name, "Name"),
                              TLArg(m_bypassApiLayer, "Bypass"));

            XrResult result = m_bypassApiLayer ? m_xrGetInstanceProcAddr(instance, name, function)
                                               : OpenXrApi::xrGetInstanceProcAddr(instance, name, function);

            // Mask hooks are opt-in, only for an extension the app enabled
            // and the downstream runtime exposes. Do not advertise/force it.
            if (m_fancyEligible && XR_SUCCEEDED(result) && function && *function) {
                if (std::strcmp(name,"xrGetVisibilityMaskKHR")==0)
                    *function=reinterpret_cast<PFN_xrVoidFunction>(&OpenXrLayer::fancyMaskThunk);
                else if (std::strcmp(name,"xrPollEvent")==0)
                    *function=reinterpret_cast<PFN_xrVoidFunction>(&OpenXrLayer::fancyPollThunk);
            }
            TraceLoggingWrite(g_traceProvider, "xrGetInstanceProcAddr", TLPArg(*function, "Function"));

            return result;
        }

        // https://www.khronos.org/registry/OpenXR/specs/1.0/html/xrspec.html#xrCreateInstance
        XrResult xrCreateInstance(const XrInstanceCreateInfo* createInfo) override {
            if (createInfo->type != XR_TYPE_INSTANCE_CREATE_INFO) {
                return XR_ERROR_VALIDATION_FAILURE;
            }

            const XrResult result = OpenXrApi::xrCreateInstance(createInfo);
            if (XR_FAILED(result)) {
                TraceLoggingWrite(g_traceProvider,
                                  "xrCreateInstance_Failed",
                                  TLArg(xr::ToCString(result), "Result"),
                                  TLArg(createInfo->applicationInfo.applicationName, "ApplicationName"));
                Log(fmt::format("xrCreateInstance failed for {}: {}\n",
                                 createInfo->applicationInfo.applicationName,
                                 xr::ToCString(result)));
                return result;
            }

            TraceLoggingWrite(g_traceProvider,
                              "xrCreateInstance",
                              TLArg(xr::ToString(createInfo->applicationInfo.apiVersion).c_str(), "ApiVersion"),
                              TLArg(createInfo->applicationInfo.applicationName, "ApplicationName"),
                              TLArg(createInfo->applicationInfo.applicationVersion, "ApplicationVersion"),
                              TLArg(createInfo->applicationInfo.engineName, "EngineName"),
                              TLArg(createInfo->applicationInfo.engineVersion, "EngineVersion"),
                              TLArg(createInfo->createFlags, "CreateFlags"));
            Log(fmt::format("Application: {}\n", createInfo->applicationInfo.applicationName));

            // Ensure the global settings.json template exists. It seeds the
            // per-app file below, and gives the user a single place to edit
            // the defaults applied to future games.
            openxr_api_layer::ensureTemplateConfig(localAppData);

            // Make sure the user has a writable, admin-free place to drop
            // custom helmet PNGs. We do NOT copy the bundled PNGs here: the
            // shipped helmet-F1_*.png set lives next to the DLL (dllHome/
            // helmets) and is read directly from there, so an installer
            // upgrade takes effect immediately. The overlay resolves a PNG
            // name against dllHome/helmets first, then this user dir (see
            // the initialize() call in xrCreateSession).
            openxr_api_layer::ensureUserHelmetsDir(localAppData / "helmets");

            // Per-app configuration: each OpenXR application gets its own
            // settings file, keyed by a sanitized version of the application
            // name. The first time a given application is seen, the file is
            // bootstrapped from the global settings.json template (always
            // present after ensureTemplateConfig). The user can then edit
            // that file per-app without affecting other games.
            m_appName = createInfo->applicationInfo.applicationName;
            m_configFilePath = openxr_api_layer::resolvePerAppConfigPath(localAppData, m_appName);

            // Route the file logger to a per-app file so debugging one
            // game doesn't mean sifting through messages from every other
            // game that ran on this machine. Messages before this point
            // (xrNegotiateLoaderApiLayerInterface's "layer is active")
            // stay in the default <LayerName>.log.
            const std::filesystem::path perAppLogPath =
                localAppData / (openxr_api_layer::sanitizeForFilename(m_appName) + ".log");
            openxr_api_layer::log::reopenLogFile(perAppLogPath);
            Log(fmt::format("Log routed to per-app file: {}\n", perAppLogPath.string()));

            m_config = openxr_api_layer::loadConfig(m_configFilePath, m_appName);
            m_helmetConfig = openxr_api_layer::loadHelmetConfig(m_configFilePath);
            ++m_configGen;
            configureFancyCrop(createInfo);
            if (!m_config.enabled) {
                Log(fmt::format("{} is disabled in {}\n", LayerName, m_configFilePath.string()));
                m_bypassApiLayer = true;
            }

            // If live_edit is on, spin up a background watcher thread that
            // polls the config file at 1 Hz. The frame thread (xrLocateViews)
            // never touches the filesystem — it only does an atomic check
            // and, when the watcher signals a change, swaps in the freshly
            // parsed config under a brief mutex.
            //
            // We start the watcher only when the layer is not being bypassed:
            // a bypassed layer will short-circuit xrLocateViews anyway, so
            // the thread would be doing nothing useful.
            if (m_config.liveEdit && !m_bypassApiLayer) {
                startLiveEditWatcher();
            }

            if (m_bypassApiLayer) {
                TraceLoggingWrite(g_traceProvider, "xrCreateInstance_Bypass");
                Log(fmt::format("{} layer will be bypassed\n", LayerName));
                return result;
            }

            for (uint32_t i = 0; i < createInfo->enabledApiLayerCount; i++) {
                TraceLoggingWrite(
                    g_traceProvider, "xrCreateInstance", TLArg(createInfo->enabledApiLayerNames[i], "ApiLayerName"));
            }
            for (uint32_t i = 0; i < createInfo->enabledExtensionCount; i++) {
                TraceLoggingWrite(
                    g_traceProvider, "xrCreateInstance", TLArg(createInfo->enabledExtensionNames[i], "ExtensionName"));
            }

            XrInstanceProperties instanceProperties = {XR_TYPE_INSTANCE_PROPERTIES};
            CHECK_XRCMD(OpenXrApi::xrGetInstanceProperties(GetXrInstance(), &instanceProperties));
            const auto runtimeName = fmt::format("{} {}.{}.{}",
                                                 instanceProperties.runtimeName,
                                                 XR_VERSION_MAJOR(instanceProperties.runtimeVersion),
                                                 XR_VERSION_MINOR(instanceProperties.runtimeVersion),
                                                 XR_VERSION_PATCH(instanceProperties.runtimeVersion));
            TraceLoggingWrite(g_traceProvider, "xrCreateInstance", TLArg(runtimeName.c_str(), "RuntimeName"));
            Log(fmt::format("Using OpenXR runtime: {}\n", runtimeName));
            m_autoRuntimeKey=runtimeName;

            return result;
        }

        // https://www.khronos.org/registry/OpenXR/specs/1.0/html/xrspec.html#xrGetSystem
        XrResult xrGetSystem(XrInstance instance, const XrSystemGetInfo* getInfo, XrSystemId* systemId) override {
            if (getInfo->type != XR_TYPE_SYSTEM_GET_INFO) {
                return XR_ERROR_VALIDATION_FAILURE;
            }

            TraceLoggingWrite(g_traceProvider,
                              "xrGetSystem",
                              TLXArg(instance, "Instance"),
                              TLArg(xr::ToCString(getInfo->formFactor), "FormFactor"));

            const XrResult result = OpenXrApi::xrGetSystem(instance, getInfo, systemId);
            if (XR_SUCCEEDED(result) && getInfo->formFactor == XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY) {
                if (*systemId != m_systemId) {
                    XrSystemProperties systemProperties{XR_TYPE_SYSTEM_PROPERTIES};
                    CHECK_XRCMD(OpenXrApi::xrGetSystemProperties(instance, *systemId, &systemProperties));
                    TraceLoggingWrite(g_traceProvider, "xrGetSystem", TLArg(systemProperties.systemName, "SystemName"));
                    Log(fmt::format("Using OpenXR system: {}\n", systemProperties.systemName));
                    if(m_autoEligible)loadAutoPlan(*systemId,systemProperties);
                }

                m_systemId = *systemId;
            }

            TraceLoggingWrite(g_traceProvider, "xrGetSystem", TLArg((int)*systemId, "SystemId"));

            return result;
        }

        // https://www.khronos.org/registry/OpenXR/specs/1.0/html/xrspec.html#xrCreateSession
        XrResult xrCreateSession(XrInstance instance,
                                 const XrSessionCreateInfo* createInfo,
                                 XrSession* session) override {
            if (createInfo->type != XR_TYPE_SESSION_CREATE_INFO) {
                return XR_ERROR_VALIDATION_FAILURE;
            }

            TraceLoggingWrite(g_traceProvider,
                              "xrCreateSession",
                              TLXArg(instance, "Instance"),
                              TLArg((int)createInfo->systemId, "SystemId"),
                              TLArg(createInfo->createFlags, "CreateFlags"));

            const XrResult result = OpenXrApi::xrCreateSession(instance, createInfo, session);
            if (XR_SUCCEEDED(result)) {
                if (isSystemHandled(createInfo->systemId)) {
                    Log("Session created for handled system\n");
                }

                TraceLoggingWrite(g_traceProvider, "xrCreateSession", TLXArg(*session, "Session"));

                m_strippedAppLayerLogged = false;  // re-arm one-shot for the new session
                if (m_autoEligible) {
                    std::lock_guard<std::mutex> lock(m_fancyMutex);
                    m_autoVerified=false;m_autoRejected=false;
                    m_fancySession=*session;
                    m_fancyAttempted=false;
                    m_fancyActive=false;
                    m_fancyPending=0;
                    m_fancyChanged={};
                    m_fancyMasks={};
                }

                // Arm the helmet overlay. Best-practices: any failure
                // here must NEVER crash the host; the overlay degrades
                // to "not armed" and the rest of the layer keeps running.
                // We pass `this` so the overlay can call downstream PFNs
                // (xrCreateSwapchain, xrAcquireSwapchainImage, …) through
                // the layer's own dispatch.
                if (!m_bypassApiLayer) {
                    try {
                        // The overlay resolves config.imageRelativePath in
                        // order: the bundled helmets/ dir next to the DLL
                        // (dllHome) first, so an updated shipped PNG is used
                        // straight away, then the user-writable helmets/ dir
                        // under localAppData for custom PNGs. Not found in
                        // either → the overlay logs an error and stays inert.
                        m_helmetOverlay.initialize(this, *session, createInfo->next,
                                                    m_helmetConfig,
                                                    {dllHome / "helmets",
                                                     localAppData / "helmets"});
                    } catch (const std::exception& exc) {
                        ErrorLog(fmt::format("HelmetOverlay::initialize threw: {}\n", exc.what()));
                    }
                }
            }

            return result;
        }

        // https://www.khronos.org/registry/OpenXR/specs/1.0/html/xrspec.html#xrDestroySession
        XrResult xrDestroySession(XrSession session) override {
            TraceLoggingWrite(g_traceProvider, "xrDestroySession", TLXArg(session, "Session"));

            if(m_autoEligible) {
                std::lock_guard<std::mutex> lock(m_fancyMutex);
                if(session==m_fancySession) {
                    m_autoVerified=false;m_autoRejected=true;
                    m_fancyActive=false; m_fancyAttempted=true; m_fancyPending=0;
                    m_fancyChanged={};m_fancyMasks={};m_fancySession=XR_NULL_HANDLE;
                }
            }
            // Release overlay resources BEFORE forwarding: once the runtime
            // destroys the session, its XrSwapchain / XrSpace handles are
            // invalid and calling the destroy PFNs on them would be UB.
            try {
                m_helmetOverlay.shutdown();
            } catch (const std::exception& exc) {
                ErrorLog(fmt::format("HelmetOverlay::shutdown threw: {}\n", exc.what()));
            }

            return OpenXrApi::xrDestroySession(session);
        }

        // https://www.khronos.org/registry/OpenXR/specs/1.0/html/xrspec.html#xrEndFrame
        XrResult xrEndFrame(XrSession session, const XrFrameEndInfo* frameEndInfo) override {
            if (!frameEndInfo || frameEndInfo->type != XR_TYPE_FRAME_END_INFO) {
                return XR_ERROR_VALIDATION_FAILURE;
            }

            // Stereo projection needs the two runtime eye poses relative
            // to the same VIEW space used by the helmet composition layer.
            // Use the base-class dispatch explicitly so this extra locate
            // bypasses our crop override and receives the runtime's raw poses.
            if (!m_bypassApiLayer && m_helmetOverlay.usesStereoProjection()) {
                const XrSpace overlaySpace = m_helmetOverlay.getViewSpace();
                if (overlaySpace != XR_NULL_HANDLE) {
                    XrViewLocateInfo overlayLocateInfo{XR_TYPE_VIEW_LOCATE_INFO};
                    overlayLocateInfo.viewConfigurationType =
                        XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
                    overlayLocateInfo.displayTime = frameEndInfo->displayTime;
                    overlayLocateInfo.space = overlaySpace;

                    XrViewState overlayViewState{XR_TYPE_VIEW_STATE};
                    XrView overlayViews[2] = {
                        {XR_TYPE_VIEW},
                        {XR_TYPE_VIEW},
                    };
                    uint32_t overlayViewCount = 0;

                    const XrResult overlayLocateResult =
                        OpenXrApi::xrLocateViews(
                            session,
                            &overlayLocateInfo,
                            &overlayViewState,
                            2,
                            &overlayViewCount,
                            overlayViews);

                    if (XR_SUCCEEDED(overlayLocateResult) &&
                        overlayViewCount == 2) {
                        m_helmetOverlay.updateStereoProjectionViews(
                            overlayViews, overlayViewCount);
                    }
                }
            }

            const XrCompositionLayerBaseHeader* helmetLayers[2] = {nullptr, nullptr};
            const uint32_t helmetLayerCount =
                (!m_bypassApiLayer && m_helmetOverlay.isArmed())
                    ? m_helmetOverlay.appendLayers(
                          frameEndInfo->displayTime, helmetLayers, 2)
                    : 0u;
            const bool haveHelmet = helmetLayerCount > 0;

            // Detect upstream-corrupt layers that would otherwise force the
            // runtime to fail the WHOLE submission with
            // XR_ERROR_SWAPCHAIN_RECT_INVALID, taking our helmet down with
            // it. Seen on LMU + OpenComposite + PimaxXR: a QUAD with
            // extent(WxH) where H is negative — looks like an OpenVR→OpenXR
            // translation forgetting to absolute-value a flipped-Y texture
            // bound. We only flag QUADs because that's the only failure
            // mode observed in the wild; PROJECTION views with bad rects
            // would need per-view surgery (clone the views array) which we
            // keep out for now.
            const auto isQuadRectInvalid = [](const XrCompositionLayerBaseHeader* layer) {
                if (!layer || layer->type != XR_TYPE_COMPOSITION_LAYER_QUAD) return false;
                const auto* q = reinterpret_cast<const XrCompositionLayerQuad*>(layer);
                return q->subImage.imageRect.extent.width <= 0 ||
                       q->subImage.imageRect.extent.height <= 0;
            };

            bool anyStrippable = false;
            if (frameEndInfo->layers) {
                for (uint32_t i = 0; i < frameEndInfo->layerCount; ++i) {
                    if (isQuadRectInvalid(frameEndInfo->layers[i])) {
                        anyStrippable = true;
                        break;
                    }
                }
            }

            // Fast path: nothing to strip and nothing to add — forward
            // untouched so the original layer array (which may live on
            // the app's stack) is not copied.
            if (!haveHelmet && !anyStrippable) {
                if(m_autoVerified){m_autoVerified=false;m_autoRejected=true;Log("AUTO CROP stopped: helmet not submitted; restart\n");}
                if(m_fancyActive.load(std::memory_order_relaxed)) disarmFancy("helmet not submitted");
                return OpenXrApi::xrEndFrame(session, frameEndInfo);
            }

            // Slow path: copy the app's layer pointers into our own array,
            // drop the invalid ones, append the helmet if armed. OpenXR
            // composition is back-to-front, so the helmet last puts it in
            // front of everything the game submitted.
            // Small-buffer optimization: normal cockpit frames need only a
            // handful of layers. No heap allocation per frame in that case.
            using LayerPtr = const XrCompositionLayerBaseHeader*;
            std::array<LayerPtr,32> localLayers{};
            std::vector<LayerPtr> overflow;
            const size_t capacity=size_t(frameEndInfo->layerCount)+helmetLayerCount;
            LayerPtr* patched=localLayers.data();
            if(capacity>localLayers.size()){overflow.resize(capacity);patched=overflow.data();}
            uint32_t patchedCount=0;
            for (uint32_t i = 0; i < frameEndInfo->layerCount; ++i) {
                const auto* layer = frameEndInfo->layers ? frameEndInfo->layers[i] : nullptr;
                if (isQuadRectInvalid(layer)) {
                    if (!m_strippedAppLayerLogged) {
                        m_strippedAppLayerLogged = true;
                        const auto* q =
                            reinterpret_cast<const XrCompositionLayerQuad*>(layer);
                        Log(fmt::format(
                            "xrEndFrame: stripped appLayer[{}] (QUAD) — invalid rect "
                            "extent({}x{}). Likely upstream submitter bug (e.g. "
                            "OpenComposite translating an OpenVR flipped-Y bound to "
                            "a negative XrExtent). The rest of the frame composites "
                            "normally.\n",
                            i, q->subImage.imageRect.extent.width,
                            q->subImage.imageRect.extent.height));
                    }
                    continue;
                }
                patched[patchedCount++]=layer;
            }
            if (haveHelmet) {
                for (uint32_t i = 0; i < helmetLayerCount; ++i) {
                    if (helmetLayers[i]) patched[patchedCount++]=helmetLayers[i];
                }
            }

            XrFrameEndInfo patchedInfo = *frameEndInfo;
            patchedInfo.layerCount = patchedCount;
            patchedInfo.layers = patched;

            const XrResult submitted=OpenXrApi::xrEndFrame(session, &patchedInfo);
            if(m_autoEligible) {
                if(XR_FAILED(submitted)||!haveHelmet) {
                    if(m_autoVerified){m_autoVerified=false;m_autoRejected=true;Log("AUTO CROP stopped: helmet submission failed; restart\n");}
                    if(m_fancyActive.load(std::memory_order_relaxed)) disarmFancy("overlay submission failed");
                } else if(!m_fancyAttempted.load(std::memory_order_relaxed)) {
                    prepareFancy(session,frameEndInfo,helmetLayers[0]);
                }
            }
            return submitted;
        }

        // https://www.khronos.org/registry/OpenXR/specs/1.0/html/xrspec.html#xrEnumerateViewConfigurationViews
        XrResult xrEnumerateViewConfigurationViews(XrInstance instance,
                                                   XrSystemId systemId,
                                                   XrViewConfigurationType viewConfigurationType,
                                                   uint32_t viewCapacityInput,
                                                   uint32_t* viewCountOutput,
                                                   XrViewConfigurationView* views) override {
            TraceLoggingWrite(g_traceProvider,
                              "xrEnumerateViewConfigurationViews",
                              TLXArg(instance, "Instance"),
                              TLArg((int)systemId, "SystemId"),
                              TLArg((int)viewConfigurationType, "ViewConfigurationType"),
                              TLArg(viewCapacityInput, "ViewCapacityInput"));

            const XrResult result = OpenXrApi::xrEnumerateViewConfigurationViews(
                instance, systemId, viewConfigurationType, viewCapacityInput, viewCountOutput, views);

            if (XR_SUCCEEDED(result) && m_config.enabled && views && viewCountOutput && viewCapacityInput > 0) {
                if(m_autoEligible) {
                    // Fancy Crop is the single automatic-mode switch. Manual
                    // factors are not used at all. Unsupported view types,
                    // no calibration, or immutable FOV keep native sizes.
                    if(!m_autoReady||systemId!=m_systemId||
                       viewConfigurationType!=XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO||
                       *viewCountOutput!=2||viewCapacityInput<2)return result;
                    if(!views[0].recommendedImageRectWidth||!views[1].recommendedImageRectWidth||
                       !views[0].recommendedImageRectHeight||!views[1].recommendedImageRectHeight)return result;
                    for(unsigned i=0;i<2;++i) {
                        auto& v=views[i];const auto& b=m_autoBounds[i];
                        const auto w=v.recommendedImageRectWidth,h=v.recommendedImageRectHeight;
                        v.recommendedImageRectWidth=fancy::autoExtent(w,b.r-b.l);
                        v.recommendedImageRectHeight=fancy::autoExtent(h,b.t-b.b);
                        if(!m_autoSized)Log(fmt::format("AUTO CROP eye {}: recommended {}x{} -> {}x{}\n",
                            i,w,h,v.recommendedImageRectWidth,v.recommendedImageRectHeight));
                    }
                    m_autoSized=true;return result;
                }
                for (uint32_t i = 0; i < *viewCountOutput && i < viewCapacityInput; i++) {
                    const uint32_t origWidth = views[i].recommendedImageRectWidth;
                    const uint32_t origHeight = views[i].recommendedImageRectHeight;

                    // Pass the view index as eyeIndex so the per-eye inner-
                    // edge factors (cropLeftRightFactor / cropRightLeftFactor)
                    // size the swapchain asymmetrically when the binocular-
                    // overlap crop is in use. View 0 is the left eye, view 1
                    // is the right eye in a primary-stereo configuration;
                    // anything beyond is treated as right-eye-equivalent
                    // by scaleSwapchainExtents.
                    const Extent2D scaled = scaleSwapchainExtents(
                        origWidth, origHeight, m_config, static_cast<int>(i));

                    views[i].recommendedImageRectWidth = scaled.width;
                    views[i].recommendedImageRectHeight = scaled.height;

                    Log(fmt::format("View[{}] resolution: {}x{} -> {}x{}\n",
                                     i, origWidth, origHeight, scaled.width, scaled.height));
                    TraceLoggingWrite(g_traceProvider,
                                      "xrEnumerateViewConfigurationViews",
                                      TLArg(i, "ViewIndex"),
                                      TLArg(origWidth, "OrigWidth"),
                                      TLArg(origHeight, "OrigHeight"),
                                      TLArg(scaled.width, "NewWidth"),
                                      TLArg(scaled.height, "NewHeight"));
                }
            }

            return result;
        }

        // https://www.khronos.org/registry/OpenXR/specs/1.0/html/xrspec.html#xrLocateViews
        XrResult xrLocateViews(XrSession session,
                               const XrViewLocateInfo* viewLocateInfo,
                               XrViewState* viewState,
                               uint32_t viewCapacityInput,
                               uint32_t* viewCountOutput,
                               XrView* views) override {
            // ---- Live-edit: pick up any config the watcher prepared --------
            // xrLocateViews is the hot path — called ~once per frame. The
            // filesystem polling now lives on m_liveEditThread (1 Hz, real
            // time, not frame-counted), so the frame thread does ZERO file
            // I/O here: just an atomic load. Only when the watcher signals
            // a change do we briefly take m_liveEditMutex to swap in the
            // pre-parsed CropConfig + HelmetOverlayConfig.
            //
            // updateLiveTunables() stays on the frame thread: the watcher
            // only prepares CPU-side data, while the overlay's runtime-
            // mutable parameters (distance_m / horizontal_fov_deg /
            // vertical_offset_deg) get pushed into the renderer here so
            // there is no cross-thread access to the D3D side.
            if (m_pendingLiveEditReady.load(std::memory_order_acquire)) {
                std::lock_guard<std::mutex> lock(m_liveEditMutex);
                if (m_pendingLiveEditReady.load(std::memory_order_relaxed)) {
                    m_config = std::move(m_pendingLiveEditConfig);
                    m_helmetConfig = std::move(m_pendingLiveEditHelmetConfig);
                    m_pendingLiveEditReady.store(false, std::memory_order_relaxed);
                    m_helmetOverlay.updateLiveTunables(m_helmetConfig);
                    ++m_configGen;
                }
            }

            TraceLoggingWrite(g_traceProvider,
                              "xrLocateViews",
                              TLXArg(session, "Session"),
                              TLArg(viewCapacityInput, "ViewCapacityInput"));

            const XrResult result = OpenXrApi::xrLocateViews(
                session, viewLocateInfo, viewState, viewCapacityInput, viewCountOutput, views);

            if (XR_SUCCEEDED(result) && m_config.enabled && views && viewCountOutput && viewCapacityInput > 0) {
                bool automatic=false;
                if(m_autoEligible&&m_autoReady&&m_autoSized&&!m_autoRejected&&viewLocateInfo&&
                   viewLocateInfo->viewConfigurationType==XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO&&
                   *viewCountOutput==2&&viewCapacityInput>=2&&session==m_fancySession&&m_helmetOverlay.isArmed()) {
                    if(!sameFov(views[0].fov,m_autoViews[0].fov)||!sameFov(views[1].fov,m_autoViews[1].fov)) {
                        rejectAuto("runtime FOV differs from calibration");
                    } else if(!m_autoVerified) {
                        // Verify the actual VIEW-space eye poses before the
                        // first narrowed projection, not against game-world poses.
                        XrView headViews[2]={{XR_TYPE_VIEW},{XR_TYPE_VIEW}};
                        if(locateHeadEyes(session,viewLocateInfo->displayTime,m_helmetOverlay.getViewSpace(),headViews)) {
                            if(!sameView(headViews[0],m_autoViews[0])||!sameView(headViews[1],m_autoViews[1]))
                                rejectAuto("head-relative eye geometry differs from calibration");
                            else {m_autoVerified=true;Log("AUTO CROP ACTIVE: calibrated aperture verified\n");}
                        }
                    }
                    automatic=m_autoVerified&&!m_autoRejected;
                }
                // A runtime FOV change invalidates a cached mask. Leave the
                // original rectangle path alone; ask the app to restore its
                // native mask and require restart for Fancy Crop.
                if(m_fancyActive.load(std::memory_order_acquire)&&viewLocateInfo&&
                   viewLocateInfo->viewConfigurationType==XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO&&
                   *viewCountOutput==2&&viewCapacityInput>=2) {
                    std::lock_guard<std::mutex> lock(m_fancyMutex);
                    if(session==m_fancySession&&m_fancyActive) {
                        for(unsigned i=0;i<2;++i) {
                            const auto& a=views[i].fov;const auto& b=m_fancyRawFov[i];
                            if(std::abs(a.angleLeft-b.angleLeft)>1e-4f||
                               std::abs(a.angleRight-b.angleRight)>1e-4f||
                               std::abs(a.angleUp-b.angleUp)>1e-4f||
                               std::abs(a.angleDown-b.angleDown)>1e-4f) {
                                disarmFancyLocked("runtime FOV changed");break;
                            }
                        }
                    }
                }
                for (uint32_t i = 0; i < *viewCountOutput && i < viewCapacityInput; i++) {
                    const XrFovf origFov = views[i].fov;

                    // Cache the narrowed FOV per view. narrowFov() does 4 tan +
                    // 4 atan calls and the runtime returns an essentially
                    // constant FOV frame-to-frame (it tracks IPD and runtime
                    // config, not head pose), so this cache hits ~every frame
                    // after the first. Memcmp on the raw XrFovf is correct
                    // because identical bit patterns produce identical atan/tan
                    // outputs — we don't need IEEE equality semantics here,
                    // just "did the input change".
                    XrFovf narrowed;
                    if(m_autoEligible&&!automatic) {
                        narrowed=origFov; // calibration/fallback session; never guess
                    } else if (i < kMaxCachedViews &&
                        m_fovCache[i].configGen == m_configGen &&
                        std::memcmp(&m_fovCache[i].origFov, &origFov, sizeof(XrFovf)) == 0) {
                        narrowed = m_fovCache[i].narrowedFov;
                    } else {
                        // View index doubles as eyeIndex; the FOV cache is
                        // already per-view (m_fovCache[i]) so the per-eye
                        // narrowed result lives in its own slot and never
                        // collides with the other eye's cache entry.
                        narrowed = automatic ? autoFov(origFov,i) : narrowFov(origFov,m_config,static_cast<int>(i));
                        if (i < kMaxCachedViews) {
                            m_fovCache[i].origFov = origFov;
                            m_fovCache[i].narrowedFov = narrowed;
                            m_fovCache[i].configGen = m_configGen;
                        }
                    }
                    views[i].fov = narrowed;

                    if (!m_fovLogged) {
                        Log(fmt::format("View[{}] FOV: L={:.3f} R={:.3f} U={:.3f} D={:.3f} -> L={:.3f} R={:.3f} U={:.3f} D={:.3f}\n",
                                         i,
                                         origFov.angleLeft, origFov.angleRight, origFov.angleUp, origFov.angleDown,
                                         views[i].fov.angleLeft, views[i].fov.angleRight,
                                         views[i].fov.angleUp, views[i].fov.angleDown));
                    }

                    TraceLoggingWrite(g_traceProvider,
                                      "xrLocateViews",
                                      TLArg(i, "ViewIndex"),
                                      TLArg(views[i].fov.angleLeft, "FovLeft"),
                                      TLArg(views[i].fov.angleRight, "FovRight"),
                                      TLArg(views[i].fov.angleUp, "FovUp"),
                                      TLArg(views[i].fov.angleDown, "FovDown"));
                }
                m_fovLogged = true;
            }

            return result;
        }

      private:
        void configureFancyCrop(const XrInstanceCreateInfo* ci) {
            if(!m_config.fancyCrop||!m_config.enabled)return;
            if(m_config.liveEdit||!m_helmetConfig.enabled||m_helmetConfig.stereoEnabled) {
                Log("AUTO/FANCY CROP unavailable: enable the flat helmet; disable live_edit and stereo_enabled; restart\n");
                return;
            }
            bool extension=false,d3d=false,otherGraphics=false;
            for(uint32_t i=0;i<ci->enabledExtensionCount;++i) {
                std::string_view n(ci->enabledExtensionNames[i]);
                if(n==XR_KHR_VISIBILITY_MASK_EXTENSION_NAME)extension=true;
                if(n=="XR_KHR_D3D11_enable"||n=="XR_KHR_D3D12_enable")d3d=true;
                if(n=="XR_KHR_vulkan_enable"||n=="XR_KHR_vulkan_enable2"||
                   n=="XR_KHR_opengl_enable"||n=="XR_KHR_opengl_es_enable")otherGraphics=true;
            }
            if(!d3d||otherGraphics){Log("AUTO/FANCY CROP unavailable: unsupported or mixed graphics binding\n");return;}
            auto resolve=[&](const char* name,auto& fn) {
                PFN_xrVoidFunction p=nullptr;
                if(XR_FAILED(m_xrGetInstanceProcAddr(GetXrInstance(),name,&p))||!p)return false;
                fn=reinterpret_cast<std::decay_t<decltype(fn)>>(p);return true;
            };
            if(!resolve("xrLocateViews",m_fancyLocateFn)){
                Log("AUTO/FANCY CROP unavailable: no downstream locate function\n");return;
            }
            m_autoEligible=true;
            m_helmetConfig.captureAlphaForFancyCrop=true;
            resolve("xrGetViewConfigurationProperties",m_autoViewPropsFn);
            m_fancyEligible=extension&&resolve("xrGetVisibilityMaskKHR",m_fancyMaskFn)&&
                                            resolve("xrPollEvent",m_fancyPollFn);
            m_autoCalPath=m_configFilePath;m_autoCalPath+=".auto_calibration.txt";
            Log("AUTOMATIC HELMET CROP enabled; manual crop values ignored\n");
            Log(m_fancyEligible?"Fancy Crop irregular visibility mask supported\n":
                                "Fancy Crop irregular mask unavailable; automatic rectangle remains supported\n");
        }

        static fancy::Eye eyeGeometry(const XrView& v) {
            const auto& a=v.pose.position;const auto& b=v.pose.orientation;
            return {{a.x,a.y,a.z},{b.x,b.y,b.z,b.w}};
        }
        static bool validAutoView(const XrView& v) {
            auto e=eyeGeometry(v);const auto& f=v.fov;
            return fancy::normalize(e)&&std::max({std::abs(e.p.x),std::abs(e.p.y),std::abs(e.p.z)})<.12&&
                std::isfinite(f.angleLeft)&&std::isfinite(f.angleRight)&&std::isfinite(f.angleDown)&&std::isfinite(f.angleUp)&&
                std::max({std::abs(f.angleLeft),std::abs(f.angleRight),std::abs(f.angleUp),std::abs(f.angleDown)})<1.56f&&
                fancy::valid(tangentRect(f));
        }
        static bool sameFov(const XrFovf& a,const XrFovf& b) {
            constexpr float t=.001f;
            return std::abs(a.angleLeft-b.angleLeft)<t&&std::abs(a.angleRight-b.angleRight)<t&&
                   std::abs(a.angleDown-b.angleDown)<t&&std::abs(a.angleUp-b.angleUp)<t;
        }
        static bool sameView(const XrView& a,const XrView& b) {
            if(!validAutoView(a)||!validAutoView(b)||!sameFov(a.fov,b.fov))return false;
            auto e=eyeGeometry(a),f=eyeGeometry(b);
            fancy::normalize(e);fancy::normalize(f);
            double dot=std::abs(e.q.x*f.q.x+e.q.y*f.q.y+e.q.z*f.q.z+e.q.w*f.q.w);
            const double dx=e.p.x-f.p.x,dy=e.p.y-f.p.y,dz=e.p.z-f.p.z;
            return dx*dx+dy*dy+dz*dz<.0015*.0015&&dot>std::cos(.003/2);
        }
        bool locateHeadEyes(XrSession session,XrTime time,XrSpace space,XrView (&views)[2]) {
            if(!m_fancyLocateFn||space==XR_NULL_HANDLE)return false;
            XrViewLocateInfo li{XR_TYPE_VIEW_LOCATE_INFO};
            li.viewConfigurationType=XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
            li.displayTime=time;li.space=space;
            XrViewState state{XR_TYPE_VIEW_STATE};uint32_t count=0;
            constexpr XrViewStateFlags validFlags=XR_VIEW_STATE_POSITION_VALID_BIT|XR_VIEW_STATE_ORIENTATION_VALID_BIT;
            return XR_SUCCEEDED(m_fancyLocateFn(session,&li,&state,2,&count,views))&&count==2&&
                   (state.viewStateFlags&validFlags)==validFlags&&validAutoView(views[0])&&validAutoView(views[1]);
        }
        XrFovf autoFov(XrFovf raw,unsigned eye) const {
            if(eye>=2)return raw;
            auto r=fancy::applyBounds(tangentRect(raw),m_autoBounds[eye]);
            return {float(std::atan(r.l)),float(std::atan(r.r)),float(std::atan(r.t)),float(std::atan(r.b))};
        }
        void rejectAuto(const char* reason) {
            m_autoRejected=true;m_autoVerified=false;
            Log(fmt::format("AUTO CROP fallback to native FOV: {}; restart after calibration. Allocated size may remain reduced this session.\n",reason));
            if(m_fancyActive.load(std::memory_order_relaxed))disarmFancy(reason);
        }
        void loadAutoPlan(XrSystemId system,const XrSystemProperties& props) {
            m_autoReady=m_autoSized=m_autoVerified=m_autoRejected=false;
            m_autoSystemKey=fmt::format("{} {}",props.systemName,props.vendorId);
            if(props.graphicsProperties.maxLayerCount<2){
                Log("AUTO CROP unavailable: compositor layer capacity below two\n");return;
            }
            XrViewConfigurationProperties vp{XR_TYPE_VIEW_CONFIGURATION_PROPERTIES};
            if(!m_autoViewPropsFn||XR_FAILED(m_autoViewPropsFn(GetXrInstance(),system,
                   XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO,&vp))||!vp.fovMutable){
                Log("AUTO CROP unavailable: runtime stereo FOV immutable or unknown\n");return;
            }
            try {
                std::ifstream file(m_autoCalPath);
                std::string magic,runtime,headset;
                if(!(file>>magic>>std::quoted(runtime)>>std::quoted(headset))||magic!="MLEDOUR_AUTO_1"||
                    runtime!=m_autoRuntimeKey||headset!=m_autoSystemKey) {
                    Log("AUTO CROP: first run calibration; restart after driving starts\n");return;
                }
                for(auto& v:m_autoViews) {
                    v={XR_TYPE_VIEW};auto& p=v.pose.position;auto& q=v.pose.orientation;auto& f=v.fov;
                    if(!(file>>p.x>>p.y>>p.z>>q.x>>q.y>>q.z>>q.w>>f.angleLeft>>f.angleRight>>f.angleDown>>f.angleUp)||
                        !validAutoView(v)){Log("AUTO CROP: invalid calibration; restart after driving starts\n");return;}
                }
                fancy::Rect uv{};fancy::Quad quad{};
                if(!m_helmetOverlay.prepareAutoCropPng(m_helmetConfig,{dllHome/"helmets",localAppData/"helmets"},uv,quad)){
                    Log("AUTO CROP: no valid transparent aperture; native FOV retained\n");return;
                }
                for(unsigned i=0;i<2;++i) {
                    if(!fancy::autoBounds(eyeGeometry(m_autoViews[i]),quad,uv,tangentRect(m_autoViews[i].fov),m_autoBounds[i])){
                        Log("AUTO CROP: unsafe aperture projection; native FOV retained\n");return;
                    }
                }
                m_autoReady=true;
                Log("AUTO CROP PLAN READY: calibrated per-eye aperture; will request reduced render sizes\n");
            } catch(...) {m_autoReady=false;Log("AUTO CROP: planning failed; native FOV retained\n");}
        }
        void saveAutoCalibration(const XrView (&views)[2]) {
            if(m_autoRuntimeKey.empty()||m_autoSystemKey.empty()||m_autoCalPath.empty()||
               !validAutoView(views[0])||!validAutoView(views[1]))return;
            if(m_autoReady&&sameView(views[0],m_autoViews[0])&&sameView(views[1],m_autoViews[1]))return;
            try {
                std::ofstream file(m_autoCalPath,std::ios::trunc);
                file<<"MLEDOUR_AUTO_1\n"<<std::quoted(m_autoRuntimeKey)<<"\n"<<std::quoted(m_autoSystemKey)<<"\n"<<std::setprecision(10);
                for(const auto& v:views) {
                    const auto& p=v.pose.position;const auto& q=v.pose.orientation;const auto& f=v.fov;
                    file<<p.x<<' '<<p.y<<' '<<p.z<<' '<<q.x<<' '<<q.y<<' '<<q.z<<' '<<q.w<<' '
                        <<f.angleLeft<<' '<<f.angleRight<<' '<<f.angleDown<<' '<<f.angleUp<<'\n';
                }
                file.flush();
                if(file.good())Log("AUTO CROP CALIBRATION SAVED: restart game for automatic reduced render sizes\n");
                else Log("AUTO CROP: failed to save calibration\n");
            } catch(...) {Log("AUTO CROP: failed to save calibration\n");}
        }

        static XrResult XRAPI_CALL fancyMaskThunk(XrSession session,XrViewConfigurationType type,
                  uint32_t index,XrVisibilityMaskTypeKHR mt,XrVisibilityMaskKHR* mask) {
            auto* self=static_cast<OpenXrLayer*>(openxr_api_layer::GetInstance());
            try { return self->fancyMask(session,type,index,mt,mask); }
            catch(...) { return XR_ERROR_RUNTIME_FAILURE; }
        }

        static XrResult XRAPI_CALL fancyPollThunk(XrInstance instance,XrEventDataBuffer* event) {
            auto* self=static_cast<OpenXrLayer*>(openxr_api_layer::GetInstance());
            try { return self->fancyPoll(instance,event); }
            catch(...) { return XR_ERROR_RUNTIME_FAILURE; }
        }

        // Native query + data query, capped before allocating anything.
        bool readNativeMask(XrSession session,uint32_t eye,XrVisibilityMaskTypeKHR mt,fancy::Mesh& out) {
            XrVisibilityMaskKHR m{XR_TYPE_VISIBILITY_MASK_KHR};
            if(XR_FAILED(m_fancyMaskFn(session,XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO,eye,mt,&m))||
               m.vertexCountOutput>100000||m.indexCountOutput>300000) return false;
            if(!m.vertexCountOutput&&!m.indexCountOutput)return true;
            if(!m.vertexCountOutput||!m.indexCountOutput)return false;
            std::vector<XrVector2f> vertices(m.vertexCountOutput);
            out.ix.resize(m.indexCountOutput);
            m.vertexCapacityInput=uint32_t(vertices.size());m.indexCapacityInput=uint32_t(out.ix.size());
            m.vertices=vertices.data();m.indices=out.ix.data();
            if(XR_FAILED(m_fancyMaskFn(session,XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO,eye,mt,&m))||
               m.vertexCountOutput>vertices.size()||m.indexCountOutput>out.ix.size()) return false;
            out.ix.resize(m.indexCountOutput);out.v.reserve(m.vertexCountOutput);
            for(uint32_t i=0;i<m.vertexCountOutput;++i)out.v.push_back({vertices[i].x,vertices[i].y});
            return fancy::valid(out);
        }

        XrResult fancyMask(XrSession session,XrViewConfigurationType type,uint32_t eye,
                           XrVisibilityMaskTypeKHR mt,XrVisibilityMaskKHR* mask) {
            if(!m_fancyMaskFn)return XR_ERROR_FUNCTION_UNSUPPORTED;
            if(m_fancyActive.load(std::memory_order_acquire)&&mask&&mask->type==XR_TYPE_VISIBILITY_MASK_KHR&&
               !mask->next&&type==XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO&&eye<2&&
               (mt==XR_VISIBILITY_MASK_TYPE_HIDDEN_TRIANGLE_MESH_KHR||mt==XR_VISIBILITY_MASK_TYPE_VISIBLE_TRIANGLE_MESH_KHR)) {
                std::lock_guard<std::mutex> lock(m_fancyMutex);
                if(m_fancyActive&&session==m_fancySession&&m_fancyChanged[eye]) {
                    const auto& mesh=m_fancyMasks[eye][mt==XR_VISIBILITY_MASK_TYPE_HIDDEN_TRIANGLE_MESH_KHR?0:1];
                    mask->vertexCountOutput=uint32_t(mesh.v.size());mask->indexCountOutput=uint32_t(mesh.ix.size());
                    if(!mask->vertexCapacityInput&&!mask->indexCapacityInput)return XR_SUCCESS;
                    if(mask->vertexCapacityInput<mesh.v.size()||mask->indexCapacityInput<mesh.ix.size())
                        return XR_ERROR_SIZE_INSUFFICIENT;
                    if(!mask->vertices||!mask->indices)return XR_ERROR_VALIDATION_FAILURE;
                    for(size_t i=0;i<mesh.v.size();++i)mask->vertices[i]={float(mesh.v[i].x),float(mesh.v[i].y)};
                    std::copy(mesh.ix.begin(),mesh.ix.end(),mask->indices);
                    if(!m_fancyDelivered){m_fancyDelivered=true;Log("FANCY CROP MESH DELIVERED; application GPU use not guaranteed\n");}
                    return XR_SUCCESS;
                }
            }
            // Includes native line-loop queries and unmodified eyes.
            return m_fancyMaskFn(session,type,eye,mt,mask);
        }

        XrResult fancyPoll(XrInstance instance,XrEventDataBuffer* event) {
            if(!m_fancyPollFn)return XR_ERROR_FUNCTION_UNSUPPORTED;
            XrResult result=m_fancyPollFn(instance,event);
            if(!event)return result;
            std::lock_guard<std::mutex> lock(m_fancyMutex);
            if(result==XR_SUCCESS&&event->type==XR_TYPE_EVENT_DATA_VISIBILITY_MASK_CHANGED_KHR) {
                auto* e=reinterpret_cast<const XrEventDataVisibilityMaskChangedKHR*>(event);
                if(e->session==m_fancySession&&m_fancyActive)disarmFancyLocked("native visibility mask changed");
            }
            if(result==XR_SUCCESS&&event->type==XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
                auto* e=reinterpret_cast<const XrEventDataSessionStateChanged*>(event);
                if(e->session==m_fancySession&&m_fancyActive&&
                   (e->state==XR_SESSION_STATE_STOPPING||e->state==XR_SESSION_STATE_LOSS_PENDING||
                    e->state==XR_SESSION_STATE_EXITING))disarmFancyLocked("session ending");
            }
            // Preserve native events; synthetic refreshes only while queue is empty.
            if(result!=XR_EVENT_UNAVAILABLE||!m_fancyPending)return result;
            unsigned eye=(m_fancyPending&1)?0:1;
            m_fancyPending&=~(1u<<eye);
            XrEventDataVisibilityMaskChangedKHR change{XR_TYPE_EVENT_DATA_VISIBILITY_MASK_CHANGED_KHR};
            change.session=m_fancySession;change.viewConfigurationType=XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;change.viewIndex=eye;
            std::memset(event,0,sizeof(*event));std::memcpy(event,&change,sizeof(change));
            return XR_SUCCESS;
        }

        void disarmFancyLocked(const char* reason) {
            if(!m_fancyActive)return;
            m_fancyActive=false;m_fancyAttempted=true;m_fancyPending=3;
            Log(fmt::format("Fancy Crop disabled: {}; refreshing native masks. Restart if the game caches a mask.\n",reason));
        }
        void disarmFancy(const char* reason) {
            std::lock_guard<std::mutex> lock(m_fancyMutex);disarmFancyLocked(reason);
        }
        static fancy::Rect tangentRect(XrFovf f) {
            return {std::tan(double(f.angleLeft)),std::tan(double(f.angleRight)),
                    std::tan(double(f.angleDown)),std::tan(double(f.angleUp))};
        }
        void prepareFancy(XrSession session,const XrFrameEndInfo* frame,const XrCompositionLayerBaseHeader* helmet) {
            // One attempt after the first successful, opaque stereo projection
            // with the actual submitted flat quad. No steady-state locate,
            // alpha scan, allocations, GPU probe or extra composition layer.
            if(!helmet||helmet->type!=XR_TYPE_COMPOSITION_LAYER_QUAD||
               frame->environmentBlendMode!=XR_ENVIRONMENT_BLEND_MODE_OPAQUE)return;
            bool stereo=false;
            for(uint32_t i=0;frame->layers&&i<frame->layerCount;++i) {
                const auto* layer=frame->layers[i];
                if(layer&&layer->type==XR_TYPE_COMPOSITION_LAYER_PROJECTION&&
                   reinterpret_cast<const XrCompositionLayerProjection*>(layer)->viewCount==2)stereo=true;
            }
            if(!stereo)return;

            std::lock_guard<std::mutex> lock(m_fancyMutex);
            if(session!=m_fancySession||m_fancyAttempted)return;
            const auto* tiles=m_helmetOverlay.getOpaqueTiles();
            if(!tiles){m_fancyAttempted=true;return;}
            const auto* quad=reinterpret_cast<const XrCompositionLayerQuad*>(helmet);
            XrView views[2]={{XR_TYPE_VIEW},{XR_TYPE_VIEW}};
            if(!locateHeadEyes(session,frame->displayTime,quad->space,views))return;
            m_fancyAttempted=true;
            saveAutoCalibration(views);
            if(!m_fancyEligible)return;
            // The actual rectangle is the calibrated one only if it has
            // been verified and applied upstream; otherwise start from raw.
            const bool useAuto=m_autoReady&&m_autoSized&&m_autoVerified&&!m_autoRejected;
            try {
                fancy::Quad q{quad->pose.position.x,quad->pose.position.y,quad->pose.position.z,quad->size.width,quad->size.height};
                for(unsigned eye=0;eye<2;++eye) {
                    const auto& v=views[eye];const auto& pos=v.pose.position;const auto& rot=v.pose.orientation;
                    fancy::Eye e{{pos.x,pos.y,pos.z},{rot.x,rot.y,rot.z,rot.w}};
                    auto raw=tangentRect(v.fov);
                    auto cropped=useAuto?fancy::applyBounds(raw,m_autoBounds[eye]):raw;
                    if(!fancy::valid(raw)||!fancy::valid(cropped))continue;
                    auto plan=fancy::build(e,q,*tiles,cropped);
                    if(plan.hidden.empty()||plan.hiddenFraction<=0||plan.hiddenFraction>=.95)continue;
                    fancy::Mesh hidden,visible;
                    if(!readNativeMask(session,eye,XR_VISIBILITY_MASK_TYPE_HIDDEN_TRIANGLE_MESH_KHR,hidden)||
                       !readNativeMask(session,eye,XR_VISIBILITY_MASK_TYPE_VISIBLE_TRIANGLE_MESH_KHR,visible))continue;
                    if(visible.ix.empty()) {
                        if(!hidden.ix.empty())continue;
                        visible=fancy::rectangle(raw);
                    }
                    auto extra=fancy::intersect(visible,plan.hidden);
                    auto kept=fancy::intersect(visible,plan.visible);
                    if(extra.ix.empty()||kept.ix.empty()||!fancy::valid(kept)||!fancy::append(hidden,extra))continue;
                    m_fancyMasks[eye][0]=std::move(hidden);m_fancyMasks[eye][1]=std::move(kept);
                    m_fancyRawFov[eye]=v.fov;m_fancyChanged[eye]=true;m_fancyPending|=1u<<eye;
                    Log(fmt::format("Fancy Crop eye {}: {:.2f} percent additional retained-rectangle area (geometric potential)\n",eye,plan.hiddenFraction*100));
                }
                if(m_fancyPending) {
                    // Record both raw FOVs even where only one eye gained hidden area.
                    m_fancyRawFov={views[0].fov,views[1].fov};
                    m_fancyDelivered=false;
                    m_fancyActive.store(true,std::memory_order_release);
                    Log("FANCY CROP READY: requesting visibility mask refresh\n");
                } else Log("Fancy Crop: no safe additional triangle mask; native masks unchanged\n");
            } catch(...) {
                m_fancyPending=0;m_fancyChanged={};m_fancyMasks={};
                Log("Fancy Crop: planning failed; native masks unchanged\n");
            }
        }

        bool m_autoEligible=false,m_autoReady=false,m_autoSized=false,m_autoVerified=false,m_autoRejected=false;
        std::filesystem::path m_autoCalPath;
        std::string m_autoRuntimeKey,m_autoSystemKey;
        PFN_xrGetViewConfigurationProperties m_autoViewPropsFn=nullptr;
        std::array<XrView,2> m_autoViews{};
        std::array<fancy::Rect,2> m_autoBounds{};
        bool m_fancyEligible=false;
        std::atomic<bool> m_fancyAttempted{false},m_fancyActive{false};
        std::mutex m_fancyMutex;
        XrSession m_fancySession=XR_NULL_HANDLE;
        PFN_xrGetVisibilityMaskKHR m_fancyMaskFn=nullptr;
        PFN_xrPollEvent m_fancyPollFn=nullptr;
        PFN_xrLocateViews m_fancyLocateFn=nullptr;
        std::array<XrFovf,2> m_fancyRawFov{};
        std::array<bool,2> m_fancyChanged{};
        std::array<std::array<fancy::Mesh,2>,2> m_fancyMasks{};
        uint32_t m_fancyPending=0;
        bool m_fancyDelivered=false;

        bool isSystemHandled(XrSystemId systemId) const {
            return systemId == m_systemId;
        }

        // Spawns m_liveEditThread. Must be called once, after m_configFilePath
        // and m_appName are set and before any frame-thread work begins
        // (i.e. from xrCreateInstance). Idempotent: a second call is a no-op.
        void startLiveEditWatcher() {
            if (m_liveEditThread.joinable()) return;
            try {
                m_configLastWriteTime = std::filesystem::last_write_time(m_configFilePath);
            } catch (...) {
                m_configLastWriteTime = {};
            }
            Log(fmt::format("Live-edit watcher starting (1 Hz), watching {}\n",
                            m_configFilePath.string()));
            m_liveEditStop.store(false, std::memory_order_relaxed);
            m_liveEditThread = std::thread([this]() { liveEditWatcherLoop(); });
        }

        // Signals the watcher to exit and joins it. Safe to call multiple
        // times and from the destructor: a never-started watcher is a no-op.
        void stopLiveEditWatcher() {
            if (!m_liveEditThread.joinable()) return;
            {
                std::lock_guard<std::mutex> lock(m_liveEditMutex);
                m_liveEditStop.store(true, std::memory_order_relaxed);
            }
            m_liveEditCv.notify_all();
            m_liveEditThread.join();
        }

        // Watcher thread body. Wakes once per second (or earlier if
        // notified for shutdown), stats m_configFilePath, and on mtime
        // change parses a fresh CropConfig + HelmetOverlayConfig and
        // hands them to the frame thread via m_pendingLiveEdit*.
        // Runs entirely off the frame thread — no OpenXR calls, no D3D.
        void liveEditWatcherLoop() {
            // Drop priority so the scheduler never preempts the frame
            // thread (which runs at NORMAL) to give us a slot. A failure
            // here is non-fatal — the watcher just keeps running at
            // NORMAL, which is the pre-fix behaviour. Nothing in the
            // loop blocks long enough that BELOW_NORMAL would cause it
            // to miss its 1 Hz cadence in any meaningful way.
            if (!::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL)) {
                Log(fmt::format("Live-edit watcher: SetThreadPriority(BELOW_NORMAL) failed, GetLastError={}\n",
                                ::GetLastError()));
            }

            while (true) {
                {
                    // Re-read the interval each iteration so tests can
                    // override it (and so a future config-driven knob would
                    // take effect without restarting the layer).
                    const auto pollInterval = getLiveEditPollInterval();
                    std::unique_lock<std::mutex> lock(m_liveEditMutex);
                    m_liveEditCv.wait_for(lock, pollInterval, [this]() {
                        return m_liveEditStop.load(std::memory_order_relaxed);
                    });
                    if (m_liveEditStop.load(std::memory_order_relaxed)) return;
                }

                std::filesystem::file_time_type mtime;
                try {
                    mtime = std::filesystem::last_write_time(m_configFilePath);
                } catch (...) {
                    // File mid-write, locked, or deleted. Try again next tick.
                    continue;
                }
                if (mtime == m_configLastWriteTime) continue;
                m_configLastWriteTime = mtime;

                CropConfig newConfig;
                HelmetOverlayConfig newHelmetConfig;
                try {
                    newConfig = openxr_api_layer::loadConfig(m_configFilePath, m_appName);
                    newHelmetConfig = openxr_api_layer::loadHelmetConfig(m_configFilePath);
                } catch (...) {
                    // Parse error or transient I/O failure. Skip this
                    // change; the frame thread keeps using the last good
                    // config. Next tick will retry if mtime moves again.
                    continue;
                }

                {
                    std::lock_guard<std::mutex> lock(m_liveEditMutex);
                    m_pendingLiveEditConfig = std::move(newConfig);
                    m_pendingLiveEditHelmetConfig = std::move(newHelmetConfig);
                    m_pendingLiveEditReady.store(true, std::memory_order_release);
                }
            }
        }

        bool m_bypassApiLayer{false};
        XrSystemId m_systemId{XR_NULL_SYSTEM_ID};

        // Crop layer state.
        CropConfig m_config;
        bool m_fovLogged{false};

        // Live-edit: a background thread polls the config file at 1 Hz
        // (real time, not frame-counted, so this is independent of the
        // application's framerate). Swapchain dimensions stay fixed
        // (xrEnumerateViewConfigurationViews runs once at session start),
        // so live_edit only picks up FOV factor changes and the helmet
        // overlay's runtime-mutable tunables.
        //
        // Threading contract:
        //  - m_configFilePath / m_appName: set once in xrCreateInstance
        //    before the watcher starts; never modified afterwards. Both
        //    threads read them lock-free.
        //  - m_configLastWriteTime: only the watcher thread reads/writes
        //    it. The frame thread never touches it.
        //  - m_pendingLiveEdit*: written by the watcher, read+consumed by
        //    the frame thread, both under m_liveEditMutex. m_pendingLiveEditReady
        //    is the lock-free fast-path flag the frame thread checks first.
        std::filesystem::path m_configFilePath;
        std::filesystem::file_time_type m_configLastWriteTime{};
        std::string m_appName;
        std::thread m_liveEditThread;
        std::mutex m_liveEditMutex;
        std::condition_variable m_liveEditCv;
        std::atomic<bool> m_liveEditStop{false};
        // alignas(64) puts m_pendingLiveEditReady on its own 64-byte cache
        // line, isolated from m_liveEditMutex / m_liveEditCv / m_liveEditStop
        // above. Without this, the watcher's per-tick mutex+cv writes (every
        // poll interval, even when the file hasn't changed) would invalidate
        // the cache line that the frame thread loads on every xrLocateViews —
        // classic false sharing. The bench shows ~+37 % missed-frames residual
        // on top of v0.3.0 even after moving the syscall off-thread; this
        // padding is the cheap experiment to see how much of that was cache
        // contention vs. inherent cost of running an extra thread.
        // 64 is the destructive-interference size on every x86_64 CPU (and on
        // ARM big cores / Apple Silicon); the build target is Windows x64.
        alignas(64) std::atomic<bool> m_pendingLiveEditReady{false};
        CropConfig m_pendingLiveEditConfig;
        HelmetOverlayConfig m_pendingLiveEditHelmetConfig;

        // Per-view cache for narrowFov(). xrLocateViews is externally
        // synchronized (OpenXR spec), so no locking is needed. 4 covers every
        // XrViewConfigurationType currently defined (MONO, STEREO,
        // QUAD_VARJO, STEREO_WITH_FOVEATED_INSET); views beyond that bypass
        // the cache without breaking correctness.
        static constexpr uint32_t kMaxCachedViews = 4u;
        struct FovCacheEntry {
            XrFovf origFov{};
            XrFovf narrowedFov{};
            uint32_t configGen{UINT32_MAX}; // sentinel: never-written entry
        };
        std::array<FovCacheEntry, kMaxCachedViews> m_fovCache{};
        // Bumped every time m_config is (re)loaded, so a live-edit reload
        // forces a full recompute on the next xrLocateViews.
        uint32_t m_configGen{0};

        // Helmet overlay: default-constructed (disabled) until the
        // settings.json loader writes into m_helmetConfig. Owning the
        // overlay by value keeps its lifetime tied to the layer instance.
        HelmetOverlayConfig m_helmetConfig{};
        HelmetOverlay m_helmetOverlay{};

        // Once-per-session guard so xrEndFrame doesn't flood the log when a
        // buggy upstream submitter sends an invalid QUAD rect every frame.
        // Reset on session creation.
        bool m_strippedAppLayerLogged{false};
    };

    // This method is required by the framework to instantiate your OpenXrApi implementation.
    OpenXrApi* GetInstance() {
        if (!g_instance) {
            g_instance = std::make_unique<OpenXrLayer>();
        }
        return g_instance.get();
    }

} // namespace openxr_api_layer

BOOL APIENTRY DllMain(HMODULE hModule, DWORD ul_reason_for_call, LPVOID lpReserved) {
    switch (ul_reason_for_call) {
    case DLL_PROCESS_ATTACH:
        TraceLoggingRegister(openxr_api_layer::log::g_traceProvider);
        break;

    case DLL_PROCESS_DETACH:
        TraceLoggingUnregister(openxr_api_layer::log::g_traceProvider);
        break;

    case DLL_THREAD_ATTACH:
    case DLL_THREAD_DETACH:
        break;
    }
    return TRUE;
}

