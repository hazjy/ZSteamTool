#include "Utils/SteamMetadata/PicsRequest.h"

#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

namespace {
    void Require(bool condition, const char* message)
    {
        if (!condition)
        {
            std::cerr << "FAIL: " << message << '\n';
            std::exit(1);
        }
    }

    void Varint(std::string& out, uint64_t value)
    {
        while (value >= 0x80)
        {
            out.push_back(static_cast<char>((value & 0x7f) | 0x80));
            value >>= 7;
        }
        out.push_back(static_cast<char>(value));
    }

    void Integer(std::string& out, uint32_t field, uint64_t value)
    {
        Varint(out, field << 3);
        Varint(out, value);
    }

    void Bytes(std::string& out, uint32_t field, const std::string& value)
    {
        Varint(out, (field << 3) | 2);
        Varint(out, value.size());
        out += value;
    }
}

int main()
{
    using Configured = std::vector<PicsRequest::ConfiguredApp>;

    // 独立线格式夹具（SteamDatabase/Protobufs: steammessages_clientserver_appinfo.proto），
    // 不由待测 schema 反向序列化，避免字段号写错也自洽。
    std::string app;
    Integer(app, 1, 548430);
    Integer(app, 2, 42128721);
    Bytes(app, 4, std::string(20, '\x12'));
    Bytes(app, 5, "appinfo body");
    Integer(app, 6, 1);
    Integer(app, 7, 1024);
    std::string package;
    Integer(package, 1, 99);
    Integer(package, 2, 17);
    Bytes(package, 4, std::string(20, '\x34'));
    Bytes(package, 5, "package body");
    std::string fixture;
    Bytes(fixture, 1, app);
    Integer(fixture, 2, 548431);
    Bytes(fixture, 3, package);
    Integer(fixture, 4, 12345);
    Integer(fixture, 5, 0);
    Integer(fixture, 6, 1);
    Integer(fixture, 7, 4096);
    Bytes(fixture, 8, "appinfo.example");
    CMsgClientPICSProductInfoResponse response;
    Require(response.ParseFromString(fixture), "parse independent PICS response fixture");
    Require(response.apps_size() == 1 && response.apps(0).appid() == 548430,
            "response field 1 carries app records");
    Require(response.unknown_appids_size() == 1 && response.unknown_appids(0) == 548431,
            "response field 2 carries unknown app ids");
    Require(response.packages_size() == 1 && response.packages(0).packageid() == 99,
            "response field 3 carries package records");
    Require(response.unknown_packageids_size() == 1 && response.unknown_packageids(0) == 12345,
            "response field 4 carries unknown package ids");
    Require(response.apps(0).change_number() == 42128721 && response.apps(0).sha().size() == 20 &&
            response.apps(0).buffer() == "appinfo body" && response.apps(0).size() == 1024,
            "app record metadata fields");
    Require(!response.meta_data_only() && response.response_pending() &&
            response.http_min_size() == 4096 && response.http_host() == "appinfo.example",
            "response envelope fields");
    CMsgClientPICSProductInfoResponse truncated;
    Require(!truncated.ParseFromString(fixture.substr(0, fixture.size() - 1)),
            "reject truncated PICS response");

    {
        CMsgClientPICSProductInfoRequest request;
        request.add_apps()->set_appid(431960);
        auto* existing = request.add_apps();
        existing->set_appid(548430);
        existing->set_access_token(77);
        request.add_packages()->set_packageid(99);
        request.set_sequence_number(42);
        request.set_single_response(true);
        request.set_meta_data_only(true);
        const Configured configured = {
            {548430, 88}, {548431, 0}, {548431, 0}, {802641, 123}, {0, 0}};
        Require(PicsRequest::Amend(request, configured), "amend native request");
        Require(request.apps_size() == 4 && request.apps(0).appid() == 431960 &&
                request.apps(1).access_token() == 77 && request.apps(2).appid() == 548431 &&
                !request.apps(2).has_access_token() && request.apps(3).access_token() == 123,
                "retain existing apps/tokens, append missing ids once, keep zero token absent");
        Require(request.meta_data_only(), "amend never clears the native metadata-only flag");
        Require(request.sequence_number() == 42 && request.single_response() &&
                request.packages_size() == 1 && request.packages(0).packageid() == 99,
                "retain native job fields while amending");
        Require(!PicsRequest::Amend(request, configured), "second amend is a no-op");
    }

    {
        CMsgClientPICSProductInfoRequest request;
        auto* appEntry = request.add_apps();
        appEntry->set_appid(548430);
        request.set_meta_data_only(true);
        const Configured configured = {{548430, 88}};
        Require(PicsRequest::Amend(request, configured), "missing access token alone is a change");
        Require(request.apps(0).access_token() == 88 && request.meta_data_only(),
                "inject token while preserving metadata-only refresh");

        CMsgClientPICSProductInfoRequest metadata;
        auto* metadataApp = metadata.add_apps();
        metadataApp->set_appid(548430);
        metadataApp->set_access_token(55);
        metadata.set_meta_data_only(true);
        Require(!PicsRequest::Amend(metadata, configured), "present token needs no rewrite");
        Require(metadata.meta_data_only(), "metadata-only refresh stays untouched");

        CMsgClientPICSProductInfoRequest full;
        auto* fullApp = full.add_apps();
        fullApp->set_appid(548430);
        fullApp->set_access_token(55);
        full.set_meta_data_only(false);
        Require(!PicsRequest::Amend(full, configured) && !full.meta_data_only(),
                "full-data request is also left unchanged when already complete");
    }

    {
        // 现场日志里的热重载请求有 101–180 个 App；原生强制完整数据会超时，这里锁死保持 meta。
        CMsgClientPICSProductInfoRequest request;
        request.set_meta_data_only(true);
        request.add_packages()->set_packageid(7);
        for (int i = 0; i < 102; ++i)
            request.add_apps()->set_appid(static_cast<uint32_t>(i + 1));
        const Configured configured = {{4150720, 77}, {5614680, 0}, {1, 0}};
        Require(PicsRequest::Amend(request, configured), "amend large metadata batch");
        Require(request.apps_size() == 104 && request.apps(102).appid() == 4150720 &&
                request.apps(102).access_token() == 77 && request.apps(103).appid() == 5614680 &&
                !request.apps(103).has_access_token(), "append missing configured apps to large batch");
        Require(request.apps(0).appid() == 1 && request.packages_size() == 1 &&
                request.meta_data_only(), "preserve large batch and native metadata-only flag");
        Require(!PicsRequest::Amend(request, configured), "large batch amend is idempotent");
    }

    {
        CMsgClientPICSProductInfoRequest request;
        request.add_apps()->set_appid(5);
        const auto before = request.SerializeAsString();
        Require(!PicsRequest::Amend(request, {}) && request.SerializeAsString() == before,
                "empty configuration leaves request byte-for-byte unchanged");
        Require(!PicsRequest::Amend(request, {{0, 99}}) && request.SerializeAsString() == before,
                "invalid ids are ignored without touching request");
    }

    std::cout << "PASS: PICS response wire fields, truncation, request amend, tokens, idempotence, "
                 "large batches and metadata-only preservation\n";
    return 0;
}
