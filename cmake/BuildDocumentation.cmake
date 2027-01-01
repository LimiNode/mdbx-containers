cmake_minimum_required(VERSION 3.18)

# Render both sites into one fresh staging directory. Never patch a source
# checkout (in particular, the tagged tree can predate this script).
find_program(DOXYGEN doxygen REQUIRED)
foreach(input STABLE_ROOT DEV_ROOT STABLE_TAG DEV_SHA OUTPUT)
    if(NOT DEFINED ${input} OR "${${input}}" STREQUAL "")
        message(FATAL_ERROR "Missing -D${input}")
    endif()
endforeach()
get_filename_component(OUTPUT "${OUTPUT}" ABSOLUTE)
if(EXISTS "${OUTPUT}")
    message(FATAL_ERROR "Choose an unused documentation staging directory")
endif()
string(LENGTH "${DEV_SHA}" sha_length)
if(NOT sha_length EQUAL 40 OR NOT DEV_SHA MATCHES "^[0-9a-f]+$")
    message(FATAL_ERROR "Expected a full development revision")
endif()
string(SUBSTRING "${DEV_SHA}" 0 12 short_sha)

function(render source channel destination)
    get_filename_component(source "${source}" ABSOLUTE)
    file(STRINGS "${source}/CMakeLists.txt" declaration REGEX "^project\\(mdbx_containers VERSION ")
    if(NOT declaration MATCHES "^project\\(mdbx_containers VERSION ([0-9]+\\.[0-9]+\\.[0-9]+) LANGUAGES ")
        message(FATAL_ERROR "Missing project version in ${source}")
    endif()
    set(version "${CMAKE_MATCH_1}")
    file(STRINGS "${source}/CMakeLists.txt" suffix REGEX "^set\\(MDBXC_VERSION_SUFFIX ")
    if(channel STREQUAL "stable")
        if(NOT STABLE_TAG STREQUAL "v${version}" OR
           (suffix AND NOT suffix STREQUAL "set(MDBXC_VERSION_SUFFIX \"\")"))
            message(FATAL_ERROR "Tag ${STABLE_TAG} is not the stable source version ${version}")
        endif()
        set(label "${version}")
        set(other "<a href=\"dev/index.html\">Development documentation</a>")
    else()
        if(NOT suffix MATCHES "^set\\(MDBXC_VERSION_SUFFIX \"(-[a-z0-9.-]+)\"\\)$")
            message(FATAL_ERROR "Development documentation requires a prerelease suffix")
        endif()
        set(label "${version}${CMAKE_MATCH_1} (${short_sha})")
        set(other "<a href=\"../index.html\">Stable documentation</a>")
    endif()

    set(work "${OUTPUT}/${channel}")
    file(MAKE_DIRECTORY "${work}" "${destination}")
    # Keep every INPUT below the same root. An out-of-tree mainpage leaks
    # absolute paths into titles and changes the directory graph.
    set(stage "${work}/source")
    file(COPY "${source}/include" "${source}/examples" "${source}/tests"
        DESTINATION "${stage}")
    if(channel STREQUAL "dev")
        # Only the development Doxyfile includes cross-linked guide pages.
        file(COPY "${source}/guides" DESTINATION "${stage}"
            FILES_MATCHING PATTERN "*.md")
        # Doxygen flattens Markdown page paths. Link non-rendered inputs to
        # this exact revision in staging only. Some pages arrive separately.
        set(blob "https://github.com/LimiNode/mdbx-containers/blob/${DEV_SHA}")
        foreach(lang IN ITEMS "" "-RU")
            foreach(page IN ITEMS "guides/numeric-key-compatibility${lang}.md"
                                  "include/mdbx_containers/sync/verified.hpp"
                                  "examples/sync_24_verified/README${lang}.md")
                if(NOT EXISTS "${stage}/${page}")
                    continue()
                endif()
                file(READ "${stage}/${page}" markdown)
                # GitHub's automatic heading slugs differ from Doxygen's.
                if(page MATCHES "^guides/")
                    string(REPLACE "](#" "](${blob}/${page}#" markdown "${markdown}")
                endif()
                get_filename_component(folder "${page}" DIRECTORY)
                foreach(target IN ITEMS tools/migrate_v101/migrate.py
                                        tests/storage_checked_open/CMakeLists.txt
                                        tests/storage_checked_open/secondary_test.py
                                        .github/workflows/ci.yml
                                        guides/sync-v0.1-readiness${lang}.md
                                        guides/build-and-test.md
                                        examples/sync_24_verified/verify.py)
                    file(RELATIVE_PATH rel "${stage}/${folder}" "${stage}/${target}")
                    string(FIND "${markdown}" "](${rel}" at)
                    if(NOT at EQUAL -1)
                        if(NOT EXISTS "${source}/${target}")
                            message(FATAL_ERROR "Missing documentation target: ${target}")
                        endif()
                        string(REPLACE "](${rel}" "](${blob}/${target}" markdown "${markdown}")
                    endif()
                endforeach()
                file(WRITE "${stage}/${page}" "${markdown}")
            endforeach()
        endforeach()
    endif()
    file(COPY "${source}/docs" DESTINATION "${stage}"
        PATTERN "html" EXCLUDE PATTERN "latex" EXCLUDE)
    file(COPY "${source}/.github/doxygen-awesome-css" DESTINATION "${stage}/.github"
        FILES_MATCHING PATTERN "*.css" PATTERN "*.js" PATTERN ".git" EXCLUDE)
    file(READ "${stage}/docs/mainpage.dox" page)
    string(REPLACE "VERSION_PLACEHOLDER" "${label}\n\n${other}" page "${page}")
    file(WRITE "${stage}/docs/mainpage.dox" "${page}")
    # GitHub needs the original .cpp URLs. Only Doxygen's input copy
    # links to its local source listings.
    file(GLOB guides "${stage}/docs/*.md")
    foreach(guide IN LISTS guides)
        file(READ "${guide}" markdown)
        foreach(example IN ITEMS sync_01_lifecycle_direct_peer sync_07_worker_observer
                                 sync_22_node_session_minimal sync_23_key_value_logical_frame)
            string(REPLACE "_" "__" encoded "${example}")
            string(REPLACE "(../examples/${example}.cpp)" "(${encoded}_8cpp_source.html)"
                markdown "${markdown}")
        endforeach()
        file(WRITE "${guide}" "${markdown}")
    endforeach()
    file(READ "${source}/Doxyfile" config)
    file(WRITE "${work}/Doxyfile" "${config}\n"
        "HTML_HEADER = \"${CMAKE_CURRENT_LIST_DIR}/../.github/doxygen-custom/header.html\"\n"
        "OUTPUT_DIRECTORY = \"${work}\"\nHTML_OUTPUT = \"${destination}\"\n"
        "PROJECT_NUMBER = \"${label}\"\nGENERATE_LATEX = NO\nQUIET = YES\n")
    execute_process(COMMAND "${DOXYGEN}" "${work}/Doxyfile"
        WORKING_DIRECTORY "${stage}" RESULT_VARIABLE result)
    if(NOT result STREQUAL "0")
        message(FATAL_ERROR "Doxygen (${channel}): ${result}")
    endif()
    file(READ "${destination}/index.html" html)
    string(FIND "${html}" "Version: ${label}</p>" found)
    if(found EQUAL -1 OR html MATCHES "VERSION_PLACEHOLDER")
        message(FATAL_ERROR "Missing or stale version in ${channel} HTML")
    endif()
    message(STATUS "${channel}: ${label}")
    file(WRITE "${destination}/version.txt" "${label}\n")
endfunction()

render("${STABLE_ROOT}" stable "${OUTPUT}/site")
# Doxygen 1.9.8 omits the old Related Pages index (one entry on v1.0.1)
# and the crawler helper. Keep their published URLs, never stale output.
if(NOT EXISTS "${OUTPUT}/site/pages.html")
    file(WRITE "${OUTPUT}/site/pages.html"
        "<!doctype html><meta charset=\"utf-8\"><title>Related Pages</title>\n"
        "<a href=\"index.html\">MDBX Containers</a>\n"
        "<h1>Related Pages</h1><a href=\"config_page.html\">Database Configuration</a>\n")
endif()
if(NOT EXISTS "${OUTPUT}/site/doxygen_crawl.html")
    file(GLOB pages RELATIVE "${OUTPUT}/site" "${OUTPUT}/site/*.html")
    set(index "<!doctype html><meta charset=\"utf-8\"><title>Validator / crawler helper</title>\n")
    foreach(path IN LISTS pages)
        string(APPEND index "<a href=\"${path}\">${path}</a>\n")
    endforeach()
    file(WRITE "${OUTPUT}/site/doxygen_crawl.html" "${index}")
endif()

render("${DEV_ROOT}" dev "${OUTPUT}/site/dev")
file(WRITE "${OUTPUT}/site/.nojekyll" "")
