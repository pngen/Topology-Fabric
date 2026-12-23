
set(TF_TEST_DEPS TopologyFabric::topology_fabric)
if(TARGET topology_fabric_cuda)
  list(APPEND TF_TEST_DEPS topology_fabric_cuda)
endif()

add_executable(tf_tests
  test_main.cpp
  test_smoke.cpp
  test_graph.cpp
  test_identity.cpp
  test_merge.cpp
  test_path.cpp
  test_ranking.cpp
  test_cost.cpp
  test_serialization.cpp
  test_snapshot.cpp
  test_diff.cpp
  test_concurrency.cpp
  test_property.cpp
  test_adversarial.cpp
  test_import.cpp
  test_validation.cpp
  test_resilience.cpp
)
target_link_libraries(tf_tests PRIVATE ${TF_TEST_DEPS})
target_compile_options(tf_tests PRIVATE ${TOPOLOGY_FABRIC_WARNINGS})
target_compile_options(tf_tests PRIVATE ${TOPOLOGY_FABRIC_TEST_DISABLE})
if(WIN32)
  target_link_libraries(tf_tests PRIVATE cfgmgr32)
endif()
add_test(NAME tf_tests COMMAND tf_tests)

# Runs the command-line program.
add_executable(tf_cli_tests test_main.cpp test_cli.cpp)
target_link_libraries(tf_cli_tests PRIVATE ${TF_TEST_DEPS})
target_compile_options(tf_cli_tests PRIVATE ${TOPOLOGY_FABRIC_WARNINGS} ${TOPOLOGY_FABRIC_TEST_DISABLE})
target_compile_definitions(tf_cli_tests PRIVATE "TF_CLI_PATH=\"$<TARGET_FILE:topology-fabric>\"")
add_dependencies(tf_cli_tests topology-fabric)
add_test(NAME tf_cli_tests COMMAND tf_cli_tests)

# Windows finds a DLL next to the program or on the PATH; the library is in
# neither place when it is built as a DLL.
if(WIN32 AND BUILD_SHARED_LIBS)
  set_tests_properties(tf_tests tf_cli_tests PROPERTIES
    ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:$<TARGET_FILE_DIR:topology_fabric>")
endif()
