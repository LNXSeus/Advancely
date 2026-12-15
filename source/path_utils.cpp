// Copyright (c) 2026 LNXSeus. All Rights Reserved.
//
// This project is proprietary software. You are granted a license to use the software as-is.
// You may not copy, distribute, modify, reverse-engineer, maintain a fork, or use this software
// or its source code in any way without the express written permission of the copyright holder.
//
// Created by Linus on 27.06.2025.
//

#include "path_utils.h" // includes main.h
#include "settings_utils.h"
#include "logger.h"
#include "profiler.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <vector>
#include <string>
#include <algorithm>
#include <cctype>


// Platform-specific includes
#ifdef _WIN32
#include <windows.h>
#include <shlobj.h>
#include <cwchar>
#include <tlhelp32.h>
#include <psapi.h>
#include <winternl.h> // For PEB structures
#else
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
#include <pwd.h>
#endif

#if defined(__APPLE__)
#include <mach-o/dyld.h>
#include <libproc.h>
#include <sys/sysctl.h>
#endif

// LOCAL HELPER FUNCTIONS
/**
 * @brief Converts DOUBLE backslashes in a path to SINGLE forward slashes.
 * This is a local helper function to ensure consistent path formats internally.
 * @param path The path string to modify in-place.
 */
void normalize_path(char *path) {
    // static because it's only used in this file
    if (path == nullptr) return; // In get_saves_path this function is only called on success (keeping it for safety)
    for (char *p = path; *p; p++) {
        // Convert backslash to forward slash
        if (*p == '\\') {
            *p = '/';
        }
    }
}

/**
 * @brief Automatically detects the default .minecraft saves path (platform-specific).
 * This is a local helper function that contains the OS-specific logic for finding
 * the Minecraft installation directory.
 * @param out_path A buffer to store the resulting path.
 * @param max_len The size of the out_path buffer.
 * @return true if the path was found, false otherwise.
 */
static bool get_auto_saves_path(char *out_path, size_t max_len) {
#ifdef _WIN32
    PWSTR appdata_path_wide = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &appdata_path_wide))) {
        char appdata_path[MAX_PATH];
        WideCharToMultiByte(CP_UTF8, 0, appdata_path_wide, -1, appdata_path, MAX_PATH, nullptr, nullptr);
        CoTaskMemFree(appdata_path_wide);
        snprintf(out_path, max_len, "%s/.minecraft/saves", appdata_path);
        return true;
    }
#else
    const char *home_dir = getenv("HOME");
    if (!home_dir) {
        struct passwd *pw = getpwuid(getuid());
        if (pw) home_dir = pw->pw_dir;
    }
    if (home_dir) { 
#if __APPLE__
    snprintf(out_path, max_len, "%s/Library/Application Support/minecraft/saves", home_dir);
#else
    snprintf(out_path, max_len, "%s/.minecraft/saves", home_dir);
#endif
    return true;
    }
#endif
    return false;
}


/**
 * @brief Scans a directory and returns the most recent modification time of any file or subdirectory within it.
 * @param dir_path The path to the directory to scan.
 * @return The timestamp of the most recently modified item, or 0 on failure.
 */
static uint64_t get_latest_modification_time(const char *dir_path) {
#ifdef _WIN32
    char search_path[MAX_PATH_LENGTH];
    snprintf(search_path, sizeof(search_path), "%s/*", dir_path);

    WIN32_FIND_DATAA find_data;
    HANDLE h_find = FindFirstFileA(search_path, &find_data);
    if (h_find == INVALID_HANDLE_VALUE) {
        return 0;
    }

    FILETIME latest_time = {0, 0};
    do {
        if (strcmp(find_data.cFileName, ".") != 0 && strcmp(find_data.cFileName, "..") != 0) {
            if (CompareFileTime(&find_data.ftLastWriteTime, &latest_time) > 0) {
                latest_time = find_data.ftLastWriteTime;
            }
        }
    } while (FindNextFileA(h_find, &find_data) != 0);
    FindClose(h_find);

    // Convert FILETIME to a single 64-bit integer for easy comparison
    return ((uint64_t) latest_time.dwHighDateTime << 32) | latest_time.dwLowDateTime;
#else // macOS and Linux
    // NEW, MORE ROBUST IMPLEMENTATION for macOS/Linux
    DIR *dir = opendir(dir_path);
    if (!dir) {
        return 0;
    }

    time_t latest_time = 0;
    struct dirent *entry;

    // First, get the modification time of the directory itself as a baseline.
    struct stat dir_stat;
    if (stat(dir_path, &dir_stat) == 0) {
        latest_time = dir_stat.st_mtime;
    }

    // Now, scan the contents of the directory for anything newer.
    while ((entry = readdir(dir)) != nullptr) {
        if (strcmp(entry->d_name, ".") != 0 && strcmp(entry->d_name, "..") != 0) {
            char full_path[MAX_PATH_LENGTH];
            snprintf(full_path, sizeof(full_path), "%s/%s", dir_path, entry->d_name);
            struct stat stat_buf;
            if (stat(full_path, &stat_buf) == 0) {
                if (stat_buf.st_mtime > latest_time) {
                    latest_time = stat_buf.st_mtime;
                }
            }
        }
    }
    closedir(dir);
    return (uint64_t) latest_time;
#endif
}


/**
 * @brief Attempts to find the most recently updated running Minecraft instance from MultiMC/Prism and get its saves path.
 * This is a cross-platform function that inspects running processes for launch arguments.
 * It now prioritizes -Djava.library.path and falls back to --gameDir.
 * @param out_path A buffer to store the resulting path.
 * @param max_len The size of the out_path buffer.
 * @return true if a path was found, false otherwise.
 */
static bool get_active_instance_saves_path(char *out_path, size_t max_len) {
    std::vector<std::string> candidate_saves_paths;

    // Fast pre-check: bail out early if no java process is running at all
    // This avoids the expensive full process scan when Minecraft is not open.
#ifdef _WIN32
    {
        HANDLE h_snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (h_snap == INVALID_HANDLE_VALUE) return false;
        bool java_found = false;
        PROCESSENTRY32 pe;
        pe.dwSize = sizeof(PROCESSENTRY32);
        if (Process32First(h_snap, &pe)) {
            do {
                if (stricmp(pe.szExeFile, "javaw.exe") == 0 || stricmp(pe.szExeFile, "java.exe") == 0) {
                    java_found = true;
                    break;
                }
            } while (Process32Next(h_snap, &pe));
        }
        CloseHandle(h_snap);
        if (!java_found) return false;
    }
#elif defined(__APPLE__)
    {
        pid_t pids[2048];
        int count = proc_listpids(PROC_ALL_PIDS, 0, pids, sizeof(pids));
        bool java_found = false;
        for (int i = 0; i < count && !java_found; i++) {
            if (pids[i] == 0) continue;
            char name[64] = {0};
            proc_name(pids[i], name, sizeof(name));
            if (strstr(name, "java")) java_found = true;
        }
        if (!java_found) return false;
    }
#else // Linux
    {
        bool java_found = false;
        DIR *quick_dir = opendir("/proc");
        if (quick_dir) {
            struct dirent *qe;
            while ((qe = readdir(quick_dir)) != nullptr && !java_found) {
                pid_t pid = atoi(qe->d_name);
                if (pid == 0) continue;
                char comm_path[64];
                snprintf(comm_path, sizeof(comm_path), "/proc/%d/comm", pid);
                FILE *f = fopen(comm_path, "r");
                if (!f) continue;
                char comm[32] = {0};
                fread(comm, 1, sizeof(comm) - 1, f);
                fclose(f);
                if (strstr(comm, "java")) java_found = true;
            }
            closedir(quick_dir);
        }
        if (!java_found) return false;
    }
#endif
    // End pre-check. A java process exists; proceed with the full scan.

#ifdef _WIN32
    HANDLE h_process_snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (h_process_snap == INVALID_HANDLE_VALUE) return false;

    PROCESSENTRY32 pe32;
    pe32.dwSize = sizeof(PROCESSENTRY32);

    if (Process32First(h_process_snap, &pe32)) {
        do {
            if (stricmp(pe32.szExeFile, "javaw.exe") == 0 || stricmp(pe32.szExeFile, "java.exe") == 0) {
                HANDLE h_process = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, pe32.th32ProcessID);
                if (h_process == nullptr) continue;

                PROCESS_BASIC_INFORMATION pbi;
                if (NtQueryInformationProcess(h_process, ProcessBasicInformation, &pbi, sizeof(pbi), nullptr) >= 0) {
                    PEB peb;
                    RTL_USER_PROCESS_PARAMETERS params;
                    if (ReadProcessMemory(h_process, pbi.PebBaseAddress, &peb, sizeof(peb), nullptr) &&
                        ReadProcessMemory(h_process, peb.ProcessParameters, &params, sizeof(params), nullptr)) {
                        wchar_t *cmd_line = (wchar_t *) malloc(params.CommandLine.Length + 2);
                        if (cmd_line && ReadProcessMemory(h_process, params.CommandLine.Buffer, cmd_line,
                                                          params.CommandLine.Length, nullptr)) {
                            cmd_line[params.CommandLine.Length / sizeof(wchar_t)] = L'\0';

                            char instance_path_mbs[MAX_PATH_LENGTH] = {0};
                            // Parsing logic for windows
                            const wchar_t *keys[] = {L"-Djava.library.path=", L"--gameDir"};
                            wchar_t extracted_path_w[MAX_PATH_LENGTH] = {0};

                            for (int i = 0; i < 2 && extracted_path_w[0] == L'\0'; ++i) {
                                const wchar_t *current_key = keys[i];
                                wchar_t *key_start = wcsstr(cmd_line, current_key);
                                if (!key_start) continue;

                                wchar_t *value_start = key_start + wcslen(current_key);
                                // For --gameDir, skip the space after the key
                                if (i == 1) {
                                    while (*value_start == L' ') value_start++;
                                }

                                wchar_t *value_end = nullptr;
                                // Check if the value is quoted
                                if (*value_start == L'"') {
                                    value_start++; // Move past opening quote
                                    value_end = wcschr(value_start, L'"');
                                }
                                // Check if the whole argument is quoted (e.g., "-Dkey=value")
                                else if (key_start > cmd_line && *(key_start - 1) == L'"') {
                                    value_end = wcschr(value_start, L'"');
                                }
                                // Else, it's an unquoted value ending at the next space or end of string
                                else {
                                    value_end = wcschr(value_start, L' ');
                                }

                                if (value_end) {
                                    wcsncpy(extracted_path_w, value_start, value_end - value_start);
                                    extracted_path_w[value_end - value_start] = L'\0';
                                } else {
                                    wcscpy(extracted_path_w, value_start);
                                }
                            }

                            if (extracted_path_w[0] != L'\0') {
                                WideCharToMultiByte(CP_UTF8, 0, extracted_path_w, -1, instance_path_mbs,
                                                    sizeof(instance_path_mbs), nullptr, nullptr);

                                // Trim /natives if the path came from Djava.library.path
                                if (wcsstr(cmd_line, keys[0])) {
                                    char *last_sep = strrchr(instance_path_mbs, '/');
                                    if (!last_sep) last_sep = strrchr(instance_path_mbs, '\\');
                                    if (last_sep && (stricmp(last_sep, "/natives") == 0 || stricmp(
                                                         last_sep, "\\natives") == 0)) {
                                        *last_sep = '\0';
                                    }
                                }

                                char path_candidate[MAX_PATH_LENGTH];
                                snprintf(path_candidate, sizeof(path_candidate), "%s/.minecraft/saves",
                                         instance_path_mbs);
                                if (path_exists(path_candidate)) {
                                    candidate_saves_paths.emplace_back(path_candidate);
                                } else {
                                    snprintf(path_candidate, sizeof(path_candidate), "%s/minecraft/saves",
                                             instance_path_mbs);
                                    if (path_exists(path_candidate)) {
                                        candidate_saves_paths.emplace_back(path_candidate);
                                    }
                                }
                            }
                            free(cmd_line);
                        }
                    }
                }
                CloseHandle(h_process);
            }
        } while (Process32Next(h_process_snap, &pe32));
    }
    CloseHandle(h_process_snap);

#elif __APPLE__
    pid_t pids[2048];
    int count = proc_listpids(PROC_ALL_PIDS, 0, pids, sizeof(pids));
    if (count > 0) {
        for (int i = 0; i < count; i++) {
            pid_t pid = pids[i];
            if (pid == 0) continue;

            int mib[3] = {CTL_KERN, KERN_PROCARGS2, pid};
            size_t arg_max;
            if (sysctl(mib, 3, nullptr, &arg_max, nullptr, 0) == -1) continue;

            char *arg_buf = (char *) malloc(arg_max);
            if (!arg_buf) continue;

            if (sysctl(mib, 3, arg_buf, &arg_max, nullptr, 0) == -1) {
                free(arg_buf);
                continue;
            }

            char *p = arg_buf + sizeof(int);
            if (!strstr(p, "java")) {
                free(arg_buf);
                continue;
            }

            while (p < arg_buf + arg_max && *p) p++;
            while (p < arg_buf + arg_max && !*p) p++;

            char instance_path[MAX_PATH_LENGTH] = {0};
            char *lib_path_str = nullptr;
            char *game_dir_str = nullptr;

            char *current_arg = p;
            while (current_arg < arg_buf + arg_max && *current_arg) {
                if (strncmp(current_arg, "-Djava.library.path=", 20) == 0) {
                    lib_path_str = current_arg + 20;
                } else if (strcmp(current_arg, "--gameDir") == 0) {
                    game_dir_str = current_arg + strlen(current_arg) + 1;
                }
                current_arg += strlen(current_arg) + 1;
            }

            if (lib_path_str) {
                strncpy(instance_path, lib_path_str, sizeof(instance_path) - 1);
                instance_path[sizeof(instance_path) - 1] = '\0';
                char *natives_suffix = strstr(instance_path, "/natives");
                if (natives_suffix && *(natives_suffix + strlen("/natives")) == '\0') {
                    *natives_suffix = '\0';
                }
            } else if (game_dir_str) {
                strncpy(instance_path, game_dir_str, sizeof(instance_path) - 1);
                instance_path[sizeof(instance_path) - 1] = '\0';
            }

            if (instance_path[0] != '\0') {
                char path_candidate[MAX_PATH_LENGTH];
                snprintf(path_candidate, sizeof(path_candidate), "%s/.minecraft/saves", instance_path);
                if (path_exists(path_candidate)) {
                    candidate_saves_paths.emplace_back(path_candidate);
                } else {
                    snprintf(path_candidate, sizeof(path_candidate), "%s/minecraft/saves", instance_path);
                    if (path_exists(path_candidate)) {
                        candidate_saves_paths.emplace_back(path_candidate);
                    }
                }
            }
            free(arg_buf);
        }
    }
#else // Linux
    DIR *proc_dir = opendir("/proc");
    if (proc_dir) {
        struct dirent *entry;
        while ((entry = readdir(proc_dir)) != nullptr) {
            pid_t pid = atoi(entry->d_name);
            if (pid == 0) continue;

            char cmdline_path[256];
            snprintf(cmdline_path, sizeof(cmdline_path), "/proc/%d/cmdline", pid);

            FILE *f = fopen(cmdline_path, "r");
            if (!f) continue;

            char args[4096] = {0};
            size_t bytes_read = fread(args, 1, sizeof(args) - 1, f);
            fclose(f);

            if (bytes_read == 0 || !strstr(args, "java")) continue;

            char instance_path[MAX_PATH_LENGTH] = {0};
            const char *p = args;

            while (p < args + bytes_read) {
                if (strncmp(p, "-Djava.library.path=", 20) == 0) {
                    strncpy(instance_path, p + 20, sizeof(instance_path) - 1);
                    instance_path[sizeof(instance_path) - 1] = '\0';
                    char *natives_suffix = strstr(instance_path, "/natives");
                    if (natives_suffix && *(natives_suffix + strlen("/natives")) == '\0') {
                        *natives_suffix = '\0';
                    }
                    break;
                }
                p += strlen(p) + 1;
            }

            if (instance_path[0] == '\0') {
                p = args;
                while (p < args + bytes_read) {
                    if (strcmp(p, "--gameDir") == 0) {
                        const char *game_dir = p + strlen(p) + 1;
                        if (game_dir < args + bytes_read) {
                            strncpy(instance_path, game_dir, sizeof(instance_path) - 1);
                            instance_path[sizeof(instance_path) - 1] = '\0';
                        }
                        break;
                    }
                    p += strlen(p) + 1;
                }
            }

            if (instance_path[0] != '\0') {
                char path_candidate[MAX_PATH_LENGTH];
                snprintf(path_candidate, sizeof(path_candidate), "%s/.minecraft/saves", instance_path);
                if (path_exists(path_candidate)) {
                    candidate_saves_paths.emplace_back(path_candidate);
                } else {
                    snprintf(path_candidate, sizeof(path_candidate), "%s/minecraft/saves", instance_path);
                    if (path_exists(path_candidate)) {
                        candidate_saves_paths.emplace_back(path_candidate);
                    }
                }
            }
        }
        closedir(proc_dir);
    }
#endif
    // --- After scanning all processes, find the most recently modified path ---
    if (candidate_saves_paths.empty()) {
        return false;
    }

    uint64_t latest_time = 0;
    std::string best_path = "";

    for (const auto &path: candidate_saves_paths) {
        uint64_t current_time = get_latest_modification_time(path.c_str());
        if (current_time > latest_time) {
            latest_time = current_time;
            best_path = path;
        }
    }

    if (!best_path.empty()) {
        log_message(LOG_INFO, "[PATH UTILS] Selected most recently modified instance: %s\n", best_path.c_str());
        strncpy(out_path, best_path.c_str(), max_len - 1);
        out_path[max_len - 1] = '\0';
        return true;
    }

    log_message(LOG_ERROR, "[PATH UTILS] No active instance found.\n");
    return false;
}


// PUBLIC FUNCTIONS

bool get_saves_path(char *out_path, size_t max_len, PathMode mode, const char *manual_path) {
    PROFILE_SCOPE("get_saves_path");
    if (!out_path || max_len == 0) return false;

    bool success = false;
    if (mode == PATH_MODE_AUTO) {
        success = get_auto_saves_path(out_path, max_len);
    } else if (mode == PATH_MODE_MANUAL) {
        if (manual_path && strlen(manual_path) > 0) {
            strncpy(out_path, manual_path, max_len - 1);
            out_path[max_len - 1] = '\0'; // Ensure nullptr-termination
            success = true;
        } else {
            log_message(LOG_ERROR, "[PATH UTILS] Manual path is empty or invalid.\n");
        }
    } else if (mode == PATH_MODE_INSTANCE) {
        success = get_active_instance_saves_path(out_path, max_len);
        if (!success) {
            // Log Info so it doesn't spam the log
            log_message(LOG_INFO, "[PATH UTILS] Could not find an active MultiMC/Prism instance.\n");
        }
    } else if (mode == PATH_MODE_FIXED_WORLD) {
        // The user supplied a full path to a specific world folder, e.g.
        //   /home/user/.minecraft/saves/MyWorld
        // The saves folder is one level up from that.
        if (manual_path && strlen(manual_path) > 0) {
            strncpy(out_path, manual_path, max_len - 1);
            out_path[max_len - 1] = '\0';
            normalize_path(out_path);
            // Strip trailing slash if present
            size_t len = strlen(out_path);
            if (len > 1 && out_path[len - 1] == '/') out_path[--len] = '\0';
            // Go up one level to get the saves folder
            char *last_slash = strrchr(out_path, '/');
            if (last_slash && last_slash != out_path) {
                *last_slash = '\0';
                success = true;
            } else {
                log_message(LOG_ERROR, "[PATH UTILS] Fixed world path has no parent directory: %s\n", manual_path);
            }
        } else {
            log_message(LOG_ERROR, "[PATH UTILS] Fixed world path is empty.\n");
        }
    }

    // normalize path
    if (success) {
        normalize_path(out_path);
    } else {
        out_path[0] = '\0';
    }

    return success;
}

static bool world_folder_has_level_dat(const char *saves_path, const char *world_name) {
    char level_dat_path[MAX_PATH_LENGTH];
    snprintf(level_dat_path, sizeof(level_dat_path), "%s/%s/level.dat", saves_path, world_name);
#ifdef _WIN32
    DWORD attributes = GetFileAttributesA(level_dat_path);
    return attributes != INVALID_FILE_ATTRIBUTES && !(attributes & FILE_ATTRIBUTE_DIRECTORY);
#else
    struct stat stat_buf;
    return stat(level_dat_path, &stat_buf) == 0 && S_ISREG(stat_buf.st_mode);
#endif
}

#ifdef _WIN32
void find_player_data_files(
    const char *saves_path,
    MC_Version version,
    bool use_stats_per_world_mod,
    const AppSettings *settings,
    char *out_world_name,
    char *out_adv_path,
    char *out_stats_path,
    char *out_unlocks_path,
    size_t max_len) {
    // Clear output paths initially
    out_world_name[0] = '\0';
    out_adv_path[0] = '\0';
    out_stats_path[0] = '\0';
    out_unlocks_path[0] = '\0';

    char latest_world_name[MAX_PATH_LENGTH] = {0};

    if (settings && settings->path_mode == PATH_MODE_FIXED_WORLD &&
        settings->fixed_world_path[0] != '\0') {
        // Fixed World Mode: extract world name from the configured path.
        char normalized[MAX_PATH_LENGTH];
        strncpy(normalized, settings->fixed_world_path, sizeof(normalized) - 1);
        normalized[sizeof(normalized) - 1] = '\0';
        normalize_path(normalized);
        size_t nlen = strlen(normalized);
        if (nlen > 1 && normalized[nlen - 1] == '/') normalized[--nlen] = '\0';
        char *last_slash = strrchr(normalized, '/');
        const char *world_name_start = last_slash ? last_slash + 1 : normalized;
        strncpy(latest_world_name, world_name_start, sizeof(latest_world_name) - 1);
        latest_world_name[sizeof(latest_world_name) - 1] = '\0';
        log_message(LOG_INFO, "[PATH UTILS] Fixed world mode. Using world: %s\n", latest_world_name);
    } else {
        // No saves folder is being tracked. Scanning anyway would build the pattern "/*", which
        // FindFirstFileA happily resolves to the root of the current drive, so the most recently
        // modified folder there (C:/Users, C:/Windows, ...) would be adopted as the world name.
        if (!saves_path || saves_path[0] == '\0') {
            strncpy(out_world_name, "No Worlds Found", max_len - 1);
            out_world_name[max_len - 1] = '\0';
            return;
        }

        // Auto/Manual/Instance: scan for the most recently modified world folder.
        char search_path[MAX_PATH_LENGTH];
        snprintf(search_path, sizeof(search_path), "%s/*", saves_path);

        WIN32_FIND_DATAA find_world_data;
        HANDLE h_find_world = FindFirstFileA(search_path, &find_world_data);
        if (h_find_world == INVALID_HANDLE_VALUE) {
            log_message(LOG_ERROR, "[PATH UTILS] Cannot find files in saves directory: %s\n", saves_path);
            return;
        }
        FILETIME latest_time = {0, 0};
        do {
            if ((find_world_data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
                strcmp(find_world_data.cFileName, ".") != 0 &&
                strcmp(find_world_data.cFileName, "..") != 0) {
                if (CompareFileTime(&find_world_data.ftLastWriteTime, &latest_time) > 0 &&
                    world_folder_has_level_dat(saves_path, find_world_data.cFileName)) {
                    latest_time = find_world_data.ftLastWriteTime;
                    strncpy(latest_world_name, find_world_data.cFileName, sizeof(latest_world_name) - 1);
                    latest_world_name[sizeof(latest_world_name) - 1] = '\0';
                }
            }
        } while (FindNextFileA(h_find_world, &find_world_data) != 0);
        FindClose(h_find_world);
    }

    if (strlen(latest_world_name) > 0) {
        strncpy(out_world_name, latest_world_name, max_len - 1);
        out_world_name[max_len - 1] = '\0';
        if (settings) {
            log_message(LOG_INFO, "[PATH UTILS] Found latest world: %s\n", out_world_name);
        }
    } else {
        strncpy(out_world_name, "No Worlds Found", max_len - 1);
        out_world_name[max_len - 1] = '\0';
    }

    // --- Determine paths based on version and mod flag ---
    if (version <= MC_VERSION_1_6_4) {
        if (use_stats_per_world_mod) {
            // LEGACY WITH MOD: Look for .dat file inside the latest world's stats folder
            if (strlen(latest_world_name) > 0) {
                char stats_search_path[MAX_PATH_LENGTH];
                snprintf(stats_search_path, sizeof(stats_search_path), "%s/%s/stats/*.dat", saves_path,
                         latest_world_name);

                WIN32_FIND_DATAA find_file_data;
                HANDLE h_find_file = FindFirstFileA(stats_search_path, &find_file_data);
                if (h_find_file != INVALID_HANDLE_VALUE) {
                    snprintf(out_stats_path, max_len, "%s/%s/stats/%s", saves_path, latest_world_name,
                             find_file_data.cFileName);
                    if (settings) {
                        log_message(LOG_INFO, "[PATH UTILS] Found legacy per-world stats file: %s\n", out_stats_path);
                    }
                    FindClose(h_find_file);
                }
            }
        } else {
            // STANDARD LEGACY: Look for global .dat file
            char mc_root_path[MAX_PATH_LENGTH];
            strncpy(mc_root_path, saves_path, sizeof(mc_root_path) - 1);
            mc_root_path[sizeof(mc_root_path) - 1] = '\0';
            char *last_slash = strrchr(mc_root_path, '/');
            if (last_slash) *last_slash = '\0';

            char stats_search_path[MAX_PATH_LENGTH];
            snprintf(stats_search_path, sizeof(stats_search_path), "%s/stats/*.dat", mc_root_path);

            WIN32_FIND_DATAA find_file_data;
            HANDLE h_find_file = FindFirstFileA(stats_search_path, &find_file_data);
            if (h_find_file != INVALID_HANDLE_VALUE) {
                snprintf(out_stats_path, max_len, "%s/stats/%s", mc_root_path, find_file_data.cFileName);
                if (settings) {
                    log_message(LOG_INFO, "[PATH UTILS] Found legacy global stats file: %s\n", out_stats_path);
                }
                FindClose(h_find_file);
            }
        }
    } else {
        // MODERN & MID-ERA: Stats and advancements are per-world .json files
        if (strlen(latest_world_name) == 0) return; // Cannot proceed without a world

        char temp_path[MAX_PATH_LENGTH];
        char sub_search_path[MAX_PATH_LENGTH];
        WIN32_FIND_DATAA find_file_data;
        HANDLE h_find_file;

        // Determine subdirectories based on version (26.1+ structure change)
        const char *stats_subdir = (version >= MC_VERSION_26_1) ? "players/stats" : "stats";
        const char *adv_subdir = (version >= MC_VERSION_26_1) ? "players/advancements" : "advancements";

        // Find stats file
        snprintf(temp_path, max_len, "%s/%s/%s", saves_path, latest_world_name, stats_subdir);
        snprintf(sub_search_path, sizeof(sub_search_path), "%s/*.json", temp_path);
        h_find_file = FindFirstFileA(sub_search_path, &find_file_data);
        if (h_find_file != INVALID_HANDLE_VALUE) {
            snprintf(out_stats_path, max_len, "%s/%s", temp_path, find_file_data.cFileName);
            if (settings) {
                log_message(LOG_INFO, "[PATH UTILS] Found mid/modern era stats file: %s\n", out_stats_path);
            }
            FindClose(h_find_file);
        }

        // Find advancements/unlocks for modern eras
        if (version >= MC_VERSION_1_12) {
            snprintf(temp_path, max_len, "%s/%s/%s", saves_path, latest_world_name, adv_subdir);
            snprintf(sub_search_path, sizeof(sub_search_path), "%s/*.json", temp_path);
            h_find_file = FindFirstFileA(sub_search_path, &find_file_data);
            if (h_find_file != INVALID_HANDLE_VALUE) {
                snprintf(out_adv_path, max_len, "%s/%s", temp_path, find_file_data.cFileName);
                FindClose(h_find_file);
            }

            if (version == MC_VERSION_25W14CRAFTMINE) {
                snprintf(temp_path, max_len, "%s/%s/unlocks", saves_path, latest_world_name);
                snprintf(sub_search_path, sizeof(sub_search_path), "%s/*.json", temp_path);
                h_find_file = FindFirstFileA(sub_search_path, &find_file_data);
                if (h_find_file != INVALID_HANDLE_VALUE) {
                    snprintf(out_unlocks_path, max_len, "%s/%s", temp_path, find_file_data.cFileName);
                    FindClose(h_find_file);
                }
            }
        }
    }
    // Normalize all found paths
    normalize_path(out_stats_path);
    normalize_path(out_adv_path);
    normalize_path(out_unlocks_path);
}
#else // LINUX/MAC
void find_player_data_files(
    const char *saves_path,
    MC_Version version,
    bool use_stats_per_world_mod,
    const AppSettings *settings,
    char *out_world_name,
    char *out_adv_path,
    char *out_stats_path,
    char *out_unlocks_path,
    size_t max_len
) {
    // Clear output paths initially
    out_world_name[0] = '\0';
    out_adv_path[0] = '\0';
    out_stats_path[0] = '\0';
    out_unlocks_path[0] = '\0';

    char latest_world_name[MAX_PATH_LENGTH] = {0};
    struct dirent *entry = nullptr;

    if (settings && settings->path_mode == PATH_MODE_FIXED_WORLD &&
        settings->fixed_world_path[0] != '\0') {
        // Fixed World Mode: extract world name from the configured path.
        char normalized[MAX_PATH_LENGTH];
        strncpy(normalized, settings->fixed_world_path, sizeof(normalized) - 1);
        normalized[sizeof(normalized) - 1] = '\0';
        normalize_path(normalized);
        size_t nlen = strlen(normalized);
        if (nlen > 1 && normalized[nlen - 1] == '/') normalized[--nlen] = '\0';
        char *last_slash = strrchr(normalized, '/');
        const char *world_name_start = last_slash ? last_slash + 1 : normalized;
        strncpy(latest_world_name, world_name_start, sizeof(latest_world_name) - 1);
        latest_world_name[sizeof(latest_world_name) - 1] = '\0';
        log_message(LOG_INFO, "[PATH UTILS] Fixed world mode. Using world: %s\n", latest_world_name);
    } else {
        // No saves folder is being tracked; opendir would just fail and log an error every call.
        if (!saves_path || saves_path[0] == '\0') {
            strncpy(out_world_name, "No Worlds Found", max_len - 1);
            out_world_name[max_len - 1] = '\0';
            return;
        }

        // Auto/Manual/Instance: scan for the most recently modified world folder.
        DIR *saves_dir = opendir(saves_path);
        if (!saves_dir) {
            log_message(LOG_ERROR, "[PATH UTILS] Cannot open saves directory: %s\n", saves_path);
            return;
        }
        time_t latest_time = 0;
        while ((entry = readdir(saves_dir)) != nullptr) {
            if (entry->d_type == DT_DIR &&
                strcmp(entry->d_name, ".") != 0 &&
                strcmp(entry->d_name, "..") != 0) {
                char world_path[MAX_PATH_LENGTH];
                snprintf(world_path, sizeof(world_path), "%s/%s", saves_path, entry->d_name);
                struct stat stat_buf;
                if (stat(world_path, &stat_buf) == 0) {
                    if (stat_buf.st_mtime > latest_time &&
                        world_folder_has_level_dat(saves_path, entry->d_name)) {
                        latest_time = stat_buf.st_mtime;
                        strncpy(latest_world_name, entry->d_name, sizeof(latest_world_name) - 1);
                        latest_world_name[sizeof(latest_world_name) - 1] = '\0';
                    }
                }
            }
        }
        closedir(saves_dir);
    }

    if (strlen(latest_world_name) > 0) {
        strncpy(out_world_name, latest_world_name, max_len - 1);
        out_world_name[max_len - 1] = '\0';
        if (settings) {
            log_message(LOG_INFO, "[PATH UTILS] Found latest world: %s\n", out_world_name);
        }
    } else {
        strncpy(out_world_name, "No Worlds Found", max_len - 1);
        out_world_name[max_len - 1] = '\0';
    }

    // --- Determine paths based on version and mod flag ---
    if (version <= MC_VERSION_1_6_4) {
        if (use_stats_per_world_mod) {
            // LEGACY WITH MOD: Look for .dat file inside the latest world's stats folder
            if (strlen(latest_world_name) > 0) {
                char stats_path_dir[MAX_PATH_LENGTH];
                snprintf(stats_path_dir, sizeof(stats_path_dir), "%s/%s/stats", saves_path, latest_world_name);
                DIR *stats_dir = opendir(stats_path_dir);
                if (stats_dir) {
                    while ((entry = readdir(stats_dir)) != nullptr) {
                        if (strstr(entry->d_name, ".dat")) {
                            snprintf(out_stats_path, max_len, "%s/%s", stats_path_dir, entry->d_name);
                            if (settings) {
                                log_message(LOG_INFO, "[PATH UTILS] Found legacy per-world stats file: %s\n",
                                            out_stats_path);
                            }
                            break;
                        }
                    }
                    closedir(stats_dir);
                }
            }
        } else {
            // STANDARD LEGACY: Look for global .dat file
            char mc_root_path[MAX_PATH_LENGTH];
            strncpy(mc_root_path, saves_path, sizeof(mc_root_path) - 1);
            mc_root_path[sizeof(mc_root_path) - 1] = '\0';
            char *last_slash = strrchr(mc_root_path, '/');
            if (last_slash) *last_slash = '\0';

            char stats_path_dir[MAX_PATH_LENGTH];
            snprintf(stats_path_dir, sizeof(stats_path_dir), "%s/stats", mc_root_path);
            DIR *stats_dir = opendir(stats_path_dir);
            if (stats_dir) {
                while ((entry = readdir(stats_dir)) != nullptr) {
                    if (strstr(entry->d_name, ".dat")) {
                        snprintf(out_stats_path, max_len, "%s/%s", stats_path_dir, entry->d_name);
                        if (settings) {
                            log_message(LOG_INFO, "[PATH UTILS] Found legacy global stats file: %s\n", out_stats_path);
                        }
                        break;
                    }
                }
                closedir(stats_dir);
            }
        }
    } else {
        // MODERN & MID-ERA: Stats and advancements are per-world .json files
        if (strlen(latest_world_name) == 0) return;

        char folder_path[MAX_PATH_LENGTH];
        DIR *dir;

        // Determine subdirectories based on version (26.1+ structure change)
        const char *stats_subdir = (version >= MC_VERSION_26_1) ? "players/stats" : "stats";
        const char *adv_subdir = (version >= MC_VERSION_26_1) ? "players/advancements" : "advancements";

        // Find stats file
        snprintf(folder_path, sizeof(folder_path), "%s/%s/%s", saves_path, latest_world_name, stats_subdir);
        dir = opendir(folder_path);
        if (dir) {
            while ((entry = readdir(dir)) != nullptr) {
                if (strstr(entry->d_name, ".json")) {
                    snprintf(out_stats_path, max_len, "%s/%s", folder_path, entry->d_name);
                    if (settings) {
                        log_message(LOG_INFO, "[PATH UTILS] Found mid/modern era stats file: %s\n", out_stats_path);
                    }
                    break;
                }
            }
            closedir(dir);
        }

        // Find advancements/unlocks for modern era
        if (version >= MC_VERSION_1_12) {
            snprintf(folder_path, sizeof(folder_path), "%s/%s/%s", saves_path, latest_world_name, adv_subdir);
            dir = opendir(folder_path);
            if (dir) {
                while ((entry = readdir(dir)) != nullptr) {
                    if (strstr(entry->d_name, ".json")) {
                        snprintf(out_adv_path, max_len, "%s/%s", folder_path, entry->d_name);
                        break;
                    }
                }
                closedir(dir);
            }
            if (version == MC_VERSION_25W14CRAFTMINE) {
                snprintf(folder_path, sizeof(folder_path), "%s/%s/unlocks", saves_path, latest_world_name);
                dir = opendir(folder_path);
                if (dir) {
                    while ((entry = readdir(dir)) != nullptr) {
                        if (strstr(entry->d_name, ".json")) {
                            snprintf(out_unlocks_path, max_len, "%s/%s", folder_path, entry->d_name);
                            break;
                        }
                    }
                    closedir(dir);
                }
            }
        }
    }
}
#endif

void find_player_data_files_for_uuid(
    const char *saves_path,
    MC_Version version,
    bool use_stats_per_world_mod,
    const char *world_name,
    const char *uuid,
    const char *username,
    char *out_adv_path,
    char *out_stats_path,
    char *out_unlocks_path,
    size_t max_len
) {
    out_adv_path[0] = '\0';
    out_stats_path[0] = '\0';
    out_unlocks_path[0] = '\0';

    if (!saves_path || !uuid || !username) return;

    char candidate[MAX_PATH_LENGTH];

    if (version <= MC_VERSION_1_6_4) {
        // Legacy: .dat files are username-based, e.g., stats_lnxseus_unsent.dat
        // Username in the filename is lowercase
        char username_lower[64];
        size_t len = strlen(username);
        if (len >= sizeof(username_lower)) len = sizeof(username_lower) - 1;
        for (size_t i = 0; i < len; i++) {
            username_lower[i] = (char) tolower((unsigned char) username[i]);
        }
        username_lower[len] = '\0';

        if (use_stats_per_world_mod) {
            // Per-world: saves/<world>/stats/stats_<username>_unsent.dat
            if (world_name && world_name[0] != '\0') {
                snprintf(candidate, sizeof(candidate), "%s/%s/stats/stats_%s_unsent.dat",
                         saves_path, world_name, username_lower);
                normalize_path(candidate);
                if (path_exists(candidate)) {
                    strncpy(out_stats_path, candidate, max_len - 1);
                    out_stats_path[max_len - 1] = '\0';
                    log_message(LOG_INFO, "[PATH UTILS] Co-op: Found legacy per-world stats for %s: %s\n",
                                username, out_stats_path);
                }
            }
        } else {
            // Global: .minecraft/stats/stats_<username>_unsent.dat
            char mc_root_path[MAX_PATH_LENGTH];
            strncpy(mc_root_path, saves_path, sizeof(mc_root_path) - 1);
            mc_root_path[sizeof(mc_root_path) - 1] = '\0';
            char *last_slash = strrchr(mc_root_path, '/');
            if (last_slash) *last_slash = '\0';

            snprintf(candidate, sizeof(candidate), "%s/stats/stats_%s_unsent.dat",
                     mc_root_path, username_lower);
            normalize_path(candidate);
            if (path_exists(candidate)) {
                strncpy(out_stats_path, candidate, max_len - 1);
                out_stats_path[max_len - 1] = '\0';
                log_message(LOG_INFO, "[PATH UTILS] Co-op: Found legacy global stats for %s: %s\n",
                            username, out_stats_path);
            }
        }
    } else {
        // Modern & Mid-era: UUID-based .json files
        if (!world_name || world_name[0] == '\0') return;

        const char *stats_subdir = (version >= MC_VERSION_26_1) ? "players/stats" : "stats";
        const char *adv_subdir = (version >= MC_VERSION_26_1) ? "players/advancements" : "advancements";

        // Stats: saves/<world>/stats/<uuid>.json
        snprintf(candidate, sizeof(candidate), "%s/%s/%s/%s.json",
                 saves_path, world_name, stats_subdir, uuid);
        normalize_path(candidate);
        if (path_exists(candidate)) {
            strncpy(out_stats_path, candidate, max_len - 1);
            out_stats_path[max_len - 1] = '\0';
            log_message(LOG_INFO, "[PATH UTILS] Co-op: Found stats for %s: %s\n", username, out_stats_path);
        }

        // Advancements: saves/<world>/advancements/<uuid>.json (1.12+)
        if (version >= MC_VERSION_1_12) {
            snprintf(candidate, sizeof(candidate), "%s/%s/%s/%s.json",
                     saves_path, world_name, adv_subdir, uuid);
            normalize_path(candidate);
            if (path_exists(candidate)) {
                strncpy(out_adv_path, candidate, max_len - 1);
                out_adv_path[max_len - 1] = '\0';
                log_message(LOG_INFO, "[PATH UTILS] Co-op: Found advancements for %s: %s\n", username, out_adv_path);
            }
        }

        // Unlocks: saves/<world>/unlocks/<uuid>.json (25w14craftmine only)
        if (version == MC_VERSION_25W14CRAFTMINE) {
            snprintf(candidate, sizeof(candidate), "%s/%s/unlocks/%s.json",
                     saves_path, world_name, uuid);
            normalize_path(candidate);
            if (path_exists(candidate)) {
                strncpy(out_unlocks_path, candidate, max_len - 1);
                out_unlocks_path[max_len - 1] = '\0';
                log_message(LOG_INFO, "[PATH UTILS] Co-op: Found unlocks for %s: %s\n", username, out_unlocks_path);
            }
        }
    }
}

// True if `name` (a directory entry, without path) is "<uuid>.json" where the
// stem is a canonical hyphenated UUID (36 chars, hyphens at 8/13/18/23). Keeps
// discovery from picking up stray non-player files in the same folder.
static bool is_uuid_json_filename(const char *name) {
    if (!name) return false;
    size_t len = strlen(name);
    if (len != 36 + 5) return false; // 36-char uuid + ".json"
    if (strcmp(name + 36, ".json") != 0) return false;
    for (int i = 0; i < 36; i++) {
        char c = name[i];
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (c != '-') return false;
        } else if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) {
            return false;
        }
    }
    return true;
}

// Scans one directory for <uuid>.json files, recording each UUID and its file
// mtime (unix ms) into the dedup vectors. If a UUID is already present, the
// newest mtime wins (a player may have files in several subfolders).
static void discover_scan_one_dir(const char *dir_path,
                                  std::vector<std::string> &uuids,
                                  std::vector<uint64_t> &mtimes_ms) {
#ifdef _WIN32
    char search[MAX_PATH_LENGTH];
    snprintf(search, sizeof(search), "%s/*.json", dir_path);
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(search, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        if (!is_uuid_json_filename(fd.cFileName)) continue;
        // FILETIME is 100ns ticks since 1601-01-01; convert to unix ms.
        ULARGE_INTEGER ft;
        ft.LowPart = fd.ftLastWriteTime.dwLowDateTime;
        ft.HighPart = fd.ftLastWriteTime.dwHighDateTime;
        uint64_t mtime_ms = (ft.QuadPart - 116444736000000000ULL) / 10000ULL;
        char uuid[48];
        strncpy(uuid, fd.cFileName, 36);
        uuid[36] = '\0';
        bool found = false;
        for (size_t i = 0; i < uuids.size(); i++) {
            if (uuids[i] == uuid) {
                if (mtime_ms > mtimes_ms[i]) mtimes_ms[i] = mtime_ms;
                found = true;
                break;
            }
        }
        if (!found) {
            uuids.emplace_back(uuid);
            mtimes_ms.push_back(mtime_ms);
        }
    } while (FindNextFileA(h, &fd));
    FindClose(h);
#else
    DIR *dir = opendir(dir_path);
    if (!dir) return;
    struct dirent *entry;
    while ((entry = readdir(dir)) != nullptr) {
        if (!is_uuid_json_filename(entry->d_name)) continue;
        char full[MAX_PATH_LENGTH];
        snprintf(full, sizeof(full), "%s/%s", dir_path, entry->d_name);
        struct stat st;
        if (stat(full, &st) != 0) continue;
        uint64_t mtime_ms = (uint64_t) st.st_mtime * 1000ULL;
        char uuid[48];
        strncpy(uuid, entry->d_name, 36);
        uuid[36] = '\0';
        bool found = false;
        for (size_t i = 0; i < uuids.size(); i++) {
            if (uuids[i] == uuid) {
                if (mtime_ms > mtimes_ms[i]) mtimes_ms[i] = mtime_ms;
                found = true;
                break;
            }
        }
        if (!found) {
            uuids.emplace_back(uuid);
            mtimes_ms.push_back(mtime_ms);
        }
    }
    closedir(dir);
#endif
}

int discover_save_folder_player_uuids(
    const char *saves_path,
    MC_Version version,
    const char *world_name,
    int max_age_days,
    char out_uuids[][48],
    uint64_t *out_mtimes_ms,
    int max_out
) {
    if (!saves_path || !world_name || world_name[0] == '\0') return 0;
    if (!out_uuids || !out_mtimes_ms || max_out <= 0) return 0;
    // Legacy stores global username-based .dat files; nothing to discover here.
    if (version <= MC_VERSION_1_6_4) return 0;

    const char *stats_subdir = (version >= MC_VERSION_26_1) ? "players/stats" : "stats";
    const char *adv_subdir = (version >= MC_VERSION_26_1) ? "players/advancements" : "advancements";

    std::vector<std::string> uuids;
    std::vector<uint64_t> mtimes_ms;

    char dir_path[MAX_PATH_LENGTH];

    // Advancements (1.12+) and stats both hold <uuid>.json; mid-era only has stats.
    if (version >= MC_VERSION_1_12) {
        snprintf(dir_path, sizeof(dir_path), "%s/%s/%s", saves_path, world_name, adv_subdir);
        normalize_path(dir_path);
        discover_scan_one_dir(dir_path, uuids, mtimes_ms);
    }
    snprintf(dir_path, sizeof(dir_path), "%s/%s/%s", saves_path, world_name, stats_subdir);
    normalize_path(dir_path);
    discover_scan_one_dir(dir_path, uuids, mtimes_ms);

    if (version == MC_VERSION_25W14CRAFTMINE) {
        snprintf(dir_path, sizeof(dir_path), "%s/%s/unlocks", saves_path, world_name);
        normalize_path(dir_path);
        discover_scan_one_dir(dir_path, uuids, mtimes_ms);
    }

    // mtime cutoff: keep only files touched within max_age_days.
    uint64_t now_ms = (uint64_t) time(nullptr) * 1000ULL;
    uint64_t max_age_ms = (max_age_days > 0)
                              ? (uint64_t) max_age_days * 24ULL * 60ULL * 60ULL * 1000ULL
                              : 0ULL;

    int count = 0;
    for (size_t i = 0; i < uuids.size() && count < max_out; i++) {
        if (max_age_ms > 0 && now_ms > mtimes_ms[i] && (now_ms - mtimes_ms[i]) > max_age_ms) {
            continue; // too stale
        }
        strncpy(out_uuids[count], uuids[i].c_str(), 47);
        out_uuids[count][47] = '\0';
        out_mtimes_ms[count] = mtimes_ms[i];
        count++;
    }
    return count;
}

bool path_exists(const char *path) {
#ifdef _WIN32
    DWORD file_attributes = GetFileAttributesA(path);
    return (file_attributes != INVALID_FILE_ATTRIBUTES);
#else
    struct stat buffer;
    return (stat(path, &buffer) == 0);
#endif
}


uint64_t get_file_mtime_ms(const char *path) {
    if (!path || path[0] == '\0') return 0;
#ifdef _WIN32
    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (!GetFileAttributesExA(path, GetFileExInfoStandard, &fad)) return 0;
    // FILETIME is 100ns ticks since 1601-01-01; convert to unix ms.
    ULARGE_INTEGER ft;
    ft.LowPart = fad.ftLastWriteTime.dwLowDateTime;
    ft.HighPart = fad.ftLastWriteTime.dwHighDateTime;
    return (uint64_t) ((ft.QuadPart - 116444736000000000ULL) / 10000ULL);
#else
    struct stat st;
    if (stat(path, &st) != 0) return 0;
    return (uint64_t) st.st_mtime * 1000ULL;
#endif
}


bool get_parent_directory(const char *original_path, char *out_path, size_t max_len, int levels) {
    if (!original_path || !out_path || max_len == 0 || levels <= 0) {
        return false;
    }

    // DEBUG: Log the initial state
    log_message(LOG_INFO, "[PATH UTILS DEBUG get_parent_directory] Start: path='%s', levels=%d\n", original_path,
                levels);

    // Copy the original path to the output buffer to work with it.
    strncpy(out_path, original_path, max_len - 1);
    out_path[max_len - 1] = '\0';

    for (int i = 0; i < levels; ++i) {
        size_t len = strlen(out_path);

        // If the path ends with a slash, remove it first to ensure we find the correct parent.
        if (len > 0 && (out_path[len - 1] == '/' || out_path[len - 1] == '\\')) {
            out_path[len - 1] = '\0';
        }

        // Find the last directory separator.
        char *last_slash = strrchr(out_path, '/');
        char *last_backslash = strrchr(out_path, '\\');
        char *separator = (last_slash > last_backslash) ? last_slash : last_backslash;

        if (separator) {
            // Truncate the string at the separator to get the parent directory.
            *separator = '\0';

            // DEBUG: Log the result of this step
            log_message(LOG_INFO, "[PATH UTILS DEBUG get_parent_directory] After level %d: path='%s'\n", i + 1,
                        out_path);

            // If the truncation resulted in an empty string (e.g., from "/saves"), it's an error.
            if (out_path[0] == '\0') {
                log_message(LOG_ERROR, "[PATH UTILS DEBUG get_parent_directory] Path became empty. Failing.\n");
                return false;
            }
        } else {
            // No more separators found, cannot go up further.
            log_message(LOG_ERROR, "[PATH UTILS DEBUG get_parent_directory] No separator found at level %d. Failing.\n",
                        i + 1);
            return false;
        }
    }

    log_message(LOG_INFO, "[PATH UTILS DEBUG get_parent_directory] Success. Final path: '%s'\n", out_path);
    return true;
}

void path_to_windows_native(char *path) {
    if (!path) return;
    for (char *p = path; *p; p++) {
        if (*p == '/') {
            *p = '\\';
        }
    }
}

// This cross-platform function gets the full path of the currently running executable.
bool get_executable_path(char *out_path, size_t max_len) {
#ifdef _WIN32
    DWORD result = GetModuleFileNameA(nullptr, out_path, (DWORD) max_len);
    if (result == 0 || result >= max_len) {
        return false;
    }
    return true;
#elif defined(__APPLE__)
    uint32_t size = (uint32_t) max_len;
    if (_NSGetExecutablePath(out_path, &size) != 0) {
        // Buffer was too small.
        return false;
    }
    return true;
#else // For Linux
    ssize_t len = readlink("/proc/self/exe", out_path, max_len - 1);
    if (len != -1) {
        out_path[len] = '\0';
        return true;
    }
    return false;
#endif
}

int list_setting_presets(char out_names[][SETTING_PRESET_NAME_LEN], int max_names) {
    if (!out_names || max_names <= 0) return 0;

    char config_dir[MAX_PATH_LENGTH];
    snprintf(config_dir, sizeof(config_dir), "%s/config", get_resources_path());

    std::vector<std::string> presets;

#ifdef _WIN32
    char search_path[MAX_PATH_LENGTH];
    snprintf(search_path, sizeof(search_path), "%s/*.json", config_dir);
    WIN32_FIND_DATAA find_data;
    HANDLE h_find = FindFirstFileA(search_path, &find_data);
    if (h_find != INVALID_HANDLE_VALUE) {
        do {
            if (find_data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            presets.emplace_back(find_data.cFileName);
        } while (FindNextFileA(h_find, &find_data) != 0);
        FindClose(h_find);
    }
#else
    DIR *dir = opendir(config_dir);
    if (dir) {
        struct dirent *entry;
        while ((entry = readdir(dir)) != nullptr) {
            if (entry->d_type == DT_DIR) continue;
            presets.emplace_back(entry->d_name);
        }
        closedir(dir);
    }
#endif

    // Keep only "<name>.json" entries, drop the extension, and exclude settings.json.
    std::vector<std::string> names;
    for (auto &fname: presets) {
        if (fname.size() <= 5) continue; // shorter than "x.json"
        if (fname.compare(fname.size() - 5, 5, ".json") != 0) continue;
        std::string base = fname.substr(0, fname.size() - 5);
        std::string lower = base;
        std::transform(lower.begin(), lower.end(), lower.begin(),
                       [](unsigned char c) { return (char) std::tolower(c); });
        if (lower == "settings") continue; // the primary settings file is never a preset
        names.push_back(base);
    }

    std::sort(names.begin(), names.end(), [](const std::string &a, const std::string &b) {
        std::string la = a, lb = b;
        std::transform(la.begin(), la.end(), la.begin(), [](unsigned char c) { return (char) std::tolower(c); });
        std::transform(lb.begin(), lb.end(), lb.begin(), [](unsigned char c) { return (char) std::tolower(c); });
        return la < lb;
    });

    int count = 0;
    for (auto &n: names) {
        if (count >= max_names) break;
        strncpy(out_names[count], n.c_str(), SETTING_PRESET_NAME_LEN - 1);
        out_names[count][SETTING_PRESET_NAME_LEN - 1] = '\0';
        count++;
    }
    return count;
}
