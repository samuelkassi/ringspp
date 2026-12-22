# Third-party notices

Rings ++ is MIT licensed. See [LICENSE](LICENSE) for the plugin and [the bundled notices](THIRD_PARTY_NOTICES.txt) for the libraries. Include both files when distributing binaries.

- [Dear ImGui 1.75](https://github.com/ocornut/imgui/tree/v1.75) provides the settings UI. The vendored copy came through Wall Dash Coach and BakkesmodPluginTemplate. Its integration includes the project header and math operator configuration. The MIT licence is also in src/third_party/imgui/LICENSE.txt. The three embedded stb headers use their MIT option.
- [JSON for Modern C++ 3.11.3](https://github.com/nlohmann/json/tree/v3.11.3) handles JSON files. The single header retains its original credits, including Hedley by Evan Nemerson, contributions by Xiang Fan, and portions from Abseil and range-v3.
- The [BakkesMod SDK](https://github.com/bakkesmodorg/BakkesModSDK) is a separate build prerequisite. Use your local installation. The source package excludes the SDK and the plugin template's property sheet.
