# SPDX-License-Identifier: GPL-3.0-only
find_package(Threads REQUIRED)
add_executable(eop_public_host tests/public_host.cpp)
target_compile_features(eop_public_host PRIVATE cxx_std_17)
target_link_libraries(eop_public_host PRIVATE EyeOfProvidence::Renderer PNG::PNG Threads::Threads)
add_test(NAME public_api_without_gpu COMMAND eop_public_host)
set_tests_properties(public_api_without_gpu PROPERTIES
  ENVIRONMENT "VK_DRIVER_FILES=${CMAKE_CURRENT_BINARY_DIR}/no-driver.json;VK_ICD_FILENAMES=${CMAKE_CURRENT_BINARY_DIR}/no-driver.json"
  TIMEOUT 25)

function(eop_check_example console generator packet option preview)
  set(edit "${CMAKE_CURRENT_BINARY_DIR}/test-edit-${packet}")
  add_test(NAME "${console}_make_edit" COMMAND ${generator} "${edit}" "${option}")
  set_tests_properties("${console}_make_edit" PROPERTIES FIXTURES_SETUP "${console}_edit")
  if(EOP_TEST_GPU)
    add_test(NAME "${console}_public_replay" COMMAND eop_public_host "${console}"
      "${CMAKE_CURRENT_SOURCE_DIR}/examples/${packet}" "${edit}"
      "${CMAKE_CURRENT_SOURCE_DIR}/docs/${preview}")
    set_tests_properties("${console}_public_replay" PROPERTIES FIXTURES_REQUIRED "${console}_edit" TIMEOUT 120)
  endif()
endfunction()

eop_check_example(ps2 eop_scene eye.ngsf --amber eye.png)
eop_check_example(psp eop_scene_psp prism.ngef --solar prism.png)
eop_check_example(gba eop_scene_gba eye.nagb --dawn tiles.png)
eop_check_example(gc eop_scene_gc observatory.ngxf --eclipse observatory.png)
