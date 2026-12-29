rme_add_test(audit_test SOURCES audit_test.cpp LIBS rme_io rme_replica rme_testing GTest::gmock)
target_compile_definitions(audit_test PRIVATE RME_AUDIT_PATH="$<TARGET_FILE:audit>")
add_dependencies(audit_test audit)
