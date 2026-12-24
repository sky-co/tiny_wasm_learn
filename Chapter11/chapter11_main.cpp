#include <cstddef>
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

#include "../com/wasm_helper.hpp"

using namespace std;

int main() {
    cout << "Start to parse wasm code..." << endl;

    const char *const json_env = std::getenv("WASM_TEST_JSON");
    if (json_env != nullptr && json_env[0] != '\0') {
        cout << "Parsing json file: " << json_env << endl;
        return RunWasmJson(json_env);
    }

    const vector<string> json_files{"data.json", "grow.json", "load.json", "store.json"};
    bool any_suite_failed = false;
    for (const string &json_file : json_files) {
        if (RunWasmJson(json_file) != EXIT_SUCCESS) {
            any_suite_failed = true;
        }
    }
    return any_suite_failed ? EXIT_FAILURE : EXIT_SUCCESS;
}
