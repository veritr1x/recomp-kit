// Shared reader for the loaded PE images' resource directories. Returned
// handles and payloads are guest addresses; no host pointer is substituted.
// The plain forms read the executable; the _in forms take a guest module
// handle: 0 or the executable's base reads the executable, an attached
// auxiliary DLL's base reads that DLL (a Director Xtra's own strings).
#pragma once
#include <cstdint>
#include <string>
#include <vector>

struct ResourceName {
    bool is_string = false;
    uint32_t id = 0;
    std::string name; // UTF-8, decoded from the directory's length-prefixed UTF-16.
};

// Type and name accept integer IDs, UTF-16 "#123", or UTF-16 names (ANSI ones
// when ansi is set, for the A entry points). Select the first language and
// return its IMAGE_RESOURCE_DATA_ENTRY address, or zero.
uint32_t resource_find(uint32_t type_id_or_name, uint32_t name_id_or_name,
                       std::string *why = nullptr, bool ansi = false);
// Validate a data-entry handle and return its image-backed payload and size.
uint32_t resource_data(uint32_t entry, uint32_t *size, std::string *why = nullptr);
// Snapshot the names before guest callbacks run; no references into the directory
// or temporary guest buffers escape this reader. False explains failure in why.
bool resource_names(uint32_t type_id_or_name, std::vector<ResourceName> *names,
                    std::string *why = nullptr);

uint32_t resource_find_in(uint32_t module, uint32_t type_id_or_name, uint32_t name_id_or_name,
                          std::string *why = nullptr, bool ansi = false);
uint32_t resource_data_in(uint32_t module, uint32_t entry, uint32_t *size,
                          std::string *why = nullptr);
bool resource_names_in(uint32_t module, uint32_t type_id_or_name, std::vector<ResourceName> *names,
                       std::string *why = nullptr);
// True for the handles the _in forms accept.
bool resource_module_known(uint32_t module);
