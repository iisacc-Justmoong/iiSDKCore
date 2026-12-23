# Inspect the actual generated framework metadata on the build host; no app is
# launched and no installed user data is accessed.
if(NOT DEFINED BUNDLE OR NOT DEFINED EXPECTED)
    message(FATAL_ERROR "A framework path and expected identifier are required")
endif()
execute_process(COMMAND /usr/bin/plutil -extract CFBundleIdentifier raw -o - "${BUNDLE}/Info.plist"
    RESULT_VARIABLE result OUTPUT_VARIABLE identifier ERROR_VARIABLE error OUTPUT_STRIP_TRAILING_WHITESPACE)
if(NOT result EQUAL 0 OR NOT identifier STREQUAL EXPECTED)
    message(FATAL_ERROR "Incorrect framework identifier for ${BUNDLE}: ${identifier} ${error}")
endif()
