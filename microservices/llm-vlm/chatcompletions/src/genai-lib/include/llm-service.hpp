//=============================================================================
//
// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear
//
//=============================================================================

#ifndef LLM_SERVICE_H
#define LLM_SERVICE_H

#include <algorithm>
#include <chrono>
#include <cmath>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>
#include <unistd.h>
#include <cstring>

#include <mutex>
#include <condition_variable>

#include "GenieCommon.h"
#include "GenieDialog.h"
#include "GenieLog.h"
#include "GenieProfile.h"
#include "GenieSampler.h"

#include "llm-buffer.h"

class Profile
{
    public:
        std::string profilePath = "profile.txt";
        Profile();
        ~Profile();
        void getJsonData();
        GenieProfile_Handle_t getProfileHandle() { return m_handle; }

    private:
        GenieProfile_Handle_t m_handle = NULL;
};

class SamplerConfig
{
    public:
        void createSamplerConfig(const std::string& configPath);
        std::string getConfigString() { return m_config; }
        void setParam(const std::string& keyStr, const std::string& valueStr);
        ~SamplerConfig();
        GenieSamplerConfig_Handle_t operator()() const { return m_handle; }
    private:
        GenieSamplerConfig_Handle_t m_handle = NULL;
        std::string m_config;
};

class Log
{
    public:
        explicit Log(GenieLog_Level_t logLevel);
        ~Log();
        GenieLog_Handle_t operator()() const { return m_handle; }
    private:
        GenieLog_Handle_t m_handle = NULL;
};

class Dialog
{
    public:
        //Config Class nested inside Dialog
        class Config
        {
            public:
                Config(const std::string& config,
                       std::shared_ptr<Profile> profile,
                       std::shared_ptr<Log> log);
                ~Config();
                // Disable both copying and moving
                Config(const Config&) = delete;
                Config& operator=(const Config&) = delete;
                Config(Config&&) = delete;
                Config& operator=(Config&&) = delete;
                GenieDialogConfig_Handle_t operator()() const { return m_handle; }
                GenieDialogConfig_Handle_t getHandle() { return m_handle; }
            private:
                GenieDialogConfig_Handle_t m_handle   = NULL;
                GenieProfile_Handle_t m_profileHandle = NULL;
        };
        Dialog(Config config);
        ~Dialog();
        // Disable both copying and moving
        Dialog(const Dialog&) = delete;
        Dialog& operator=(const Dialog&) = delete;
        Dialog(Dialog&&) = delete;
        Dialog& operator=(Dialog&&) = delete;
        void query(const std::string prompt, GenieDialog_SentenceCode_t sentencCode,
        void* userData);
        void save(const std::string name);
        void restore(const std::string name);
        void reset();

        void getSampler();
        void applySamplerConfig(GenieSamplerConfig_Handle_t samplerConfigHandle);
        void setMaxNumTokens(const int maxNumTokens);

        static void queryCallback(const char* responseStr,
            const GenieDialog_SentenceCode_t sentenceCode,
            const void* userData);
    private:
        GenieDialog_Handle_t m_handle         = NULL;
        GenieSampler_Handle_t m_samplerHandle = NULL;
};


class LLMObject
{
    public:

        LLMObject(std::string model, std::string config_path, std::string sampler_config_path, bool streaming);
        ~LLMObject() {delete diag;}
        // Disable both copying and moving
        LLMObject(const LLMObject&) = delete;
        LLMObject& operator=(const LLMObject&) = delete;
        LLMObject(LLMObject&&) = delete;
        LLMObject& operator=(LLMObject&&) = delete;

        std::unique_ptr<Query> query;
        std::shared_ptr<Profile> profiler;

        char id[256];

        bool stream;

        char modelSelected[256];

        LLMTokenCallback tokenCallback = nullptr;
        std::atomic_bool contextExceeded{false};

        void chat_completion_create ();

        void resetDialog();

    private:
        Dialog *diag;
        std::shared_ptr<Log> logger;
        std::string config{};
        std::string prompt{};
        std::string savePath{};
        std::string restorePath{};
        std::string profilePath;
        std::vector<Message> conversation;
        std::string sc_configPath;
};

typedef struct {
    bool* stream;
    LLMObject* llmObj;
    bool in_think = false;
    std::string think_carry;
    std::string active_think_end;
} QueryStruct;

#endif// LLM_SERVICE_H
