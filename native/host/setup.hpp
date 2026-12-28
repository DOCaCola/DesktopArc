// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "installation.hpp"
#include <optional>
#include <functional>
#include <span>
#include <windows.h>

namespace arc::host::setup {
struct Options {
    std::optional<bool> advertise, console_sign_in, virtual_displays;
    fs::path package;
    std::string pin;
};
Options options(std::span<const std::wstring_view> args);

struct Record {
    std::vector<std::string> firewall_rules;
    bool sas_changed = false;
    std::optional<DWORD> sas_previous;
    bool vdd_installed_by_us = false;
    std::optional<std::string> vdd_published_inf, vdd_package_hash;
    bool service_installed = false, credential_provider_registered = false;

    static Record load(const fs::path &data);
    void save(const fs::path &data) const;
};

struct Published {
    std::string name;
    bool added;
};

// Only the Windows operations are substituted in the installer tests.
struct Machine {
    virtual ~Machine() = default;
    virtual void prepare(const fs::path &data) = 0;
    virtual HKEY registry() = 0;
    virtual bool stop() = 0;
    virtual void prepare_display_directory() = 0;
    virtual void account(const fs::path &data, bool install) = 0;
    virtual void firewall(const wchar_t *name, const Rule *rule) = 0;
    virtual void configure(const fs::path &root, bool &created) = 0;
    virtual void start(bool first_install) = 0;
    virtual void remove_service() = 0;
    virtual bool driver_present() = 0;
    virtual Published publish(const fs::path &inf) = 0;
    virtual void create_node() = 0;
    virtual void bind(const fs::path &inf) = 0;
    virtual void disable_node() = 0;
    virtual void remove_node() = 0;
    virtual void remove_package(const std::string &name) = 0;
};
void wait_for_running(const std::function<SERVICE_STATUS()> &query, const fs::path &data);
void install(Machine &, const fs::path &root, const fs::path &data, const Options &);
void uninstall(Machine &, const fs::path &data);
void change_driver(Machine &, const fs::path &data, const Options &);
Options driver_options(std::span<const std::wstring_view> args);
void command(const fs::path &root, std::span<const std::wstring_view> args);
} // namespace arc::host::setup
