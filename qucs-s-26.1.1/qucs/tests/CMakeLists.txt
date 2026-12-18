# Unit tests for the qucs-s core. Each test is a small QtTest executable that
# links the same objects as the application (qucs-core) and runs headless
# (QT_QPA_PLATFORM=offscreen), so it can be driven by CTest and by CI under
# the sanitizers.

find_package(Qt6 COMPONENTS Test QUIET)
if(NOT Qt6Test_FOUND)
  message(STATUS "Qt6::Test not found - qucs-s unit tests will not be built")
  return()
endif()

set(QUCS_EXAMPLES_DIR "${CMAKE_SOURCE_DIR}/examples")

# Each test links the core as the application does: its objects and the
# static libraries, a copy in every executable. With QUCS_SHARED_TEST_CORE
# they are linked once instead, into a shared library every test uses - for
# a build where the copies cost: a Debug build under the sanitizers on Linux
# wrote the core's debug info into each of some 95 tests, 89 GB (CI turns
# it on). The tests are compiled as before; only their link differs.
option(QUCS_SHARED_TEST_CORE "Link the unit tests against one shared library of the core, not each a copy of it" OFF)
if(QUCS_SHARED_TEST_CORE)
  if(CMAKE_VERSION VERSION_LESS 3.24)
    message(FATAL_ERROR "QUCS_SHARED_TEST_CORE needs CMake 3.24 or later (LINK_LIBRARY:WHOLE_ARCHIVE)")
  endif()
  # The project's static libraries whole (a test calls what the core does
  # not), the others - Qt, zlib through gdstk, util - as they are.
  set(QUCS_OWN_LIBRARIES components diagrams dialogs geometry paintings extsimkernels spicecomponents magnetics qt3_compat fem layoutrouter gdstk)
  set(QUCS_OTHER_LIBRARIES ${QUCS_LINK_LIBRARIES})
  list(REMOVE_ITEM QUCS_OTHER_LIBRARIES ${QUCS_OWN_LIBRARIES})
  string(JOIN "," QUCS_OWN_LIBRARIES_LIST ${QUCS_OWN_LIBRARIES})
  add_library(qucs-test-core SHARED $<TARGET_OBJECTS:qucs-core>)
  set_target_properties(qucs-test-core PROPERTIES AUTOMOC OFF AUTORCC OFF AUTOUIC OFF)
  target_link_libraries(qucs-test-core
    PUBLIC ${QUCS_OTHER_LIBRARIES}
    PRIVATE "$<LINK_LIBRARY:WHOLE_ARCHIVE,${QUCS_OWN_LIBRARIES_LIST}>")
  # (gdstk's headers and zlib, as linking it gave them: test_layout_doc
  # reads the headers and writes a .gds.gz itself.)
  find_package(ZLIB REQUIRED)
  target_link_libraries(qucs-test-core PUBLIC ZLIB::ZLIB)
  target_include_directories(qucs-test-core SYSTEM INTERFACE $<TARGET_PROPERTY:gdstk,INTERFACE_INCLUDE_DIRECTORIES>)
  # (The multiphysics engine's headers likewise: a window's test reads them.)
  target_include_directories(qucs-test-core SYSTEM INTERFACE
    $<TARGET_PROPERTY:fem,INTERFACE_INCLUDE_DIRECTORIES>
    $<TARGET_PROPERTY:eigen,INTERFACE_INCLUDE_DIRECTORIES>
    $<TARGET_PROPERTY:cdt,INTERFACE_INCLUDE_DIRECTORIES>)
  target_compile_definitions(qucs-test-core INTERFACE $<TARGET_PROPERTY:fem,INTERFACE_COMPILE_DEFINITIONS>)
  set(QUCS_TEST_CORE_OBJECTS "")
  set(QUCS_TEST_LINK_LIBRARIES qucs-test-core)
else()
  set(QUCS_TEST_CORE_OBJECTS $<TARGET_OBJECTS:qucs-core>)
  set(QUCS_TEST_LINK_LIBRARIES ${QUCS_LINK_LIBRARIES})
endif()

# qucs_add_test(<name>) : builds tests/<name>.cpp and registers it with CTest.
function(qucs_add_test name)
  add_executable(${name}
    ${name}.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/sanitizer_options.cpp
    ${QUCS_TEST_CORE_OBJECTS}
    ${CMAKE_CURRENT_SOURCE_DIR}/../qucs.qrc)
  target_include_directories(${name} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/..)
  target_compile_definitions(${name} PRIVATE
    QUCS_EXAMPLES_DIR="${QUCS_EXAMPLES_DIR}"
    HAVE_CONFIG_H)
  target_link_libraries(${name} ${QUCS_TEST_LINK_LIBRARIES} Qt6::Test)
  add_test(NAME ${name} COMMAND ${name})
  set_tests_properties(${name} PROPERTIES
    # UBSan only prints by default; make a report fail the test.
    # QUCS_CLAUDE: no test reaches a claude program installed on the machine
    # QUCS_GH: nor GitHub, through a gh the Claude Code dock's git bar would ask
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen;ASAN_OPTIONS=detect_leaks=0;UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1;QUCS_CLAUDE=/nonexistent/claude;QUCS_GH=/nonexistent/gh"
    TIMEOUT 300)
endfunction()

# qucs_add_fem_test(<name>) : a test of the multiphysics engine alone
# (multiphysics/, Qt Core): no window, no core of the application - quick to
# build, under the sanitizers too.
function(qucs_add_fem_test name)
  add_executable(${name} ${name}.cpp)
  target_link_libraries(${name} fem Qt6::Test)
  target_compile_definitions(${name} PRIVATE QUCS_EXAMPLES_DIR="${QUCS_EXAMPLES_DIR}")
  add_test(NAME ${name} COMMAND ${name})
  # (A sanitized Debug build on CI's runners: the semiconductors' solves
  # take minutes there.)
  set_tests_properties(${name} PROPERTIES
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen;ASAN_OPTIONS=detect_leaks=0;UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1"
    TIMEOUT 900)
endfunction()

# qucs_add_router_test(<name>) : a test of the layout viewer's metal router
# alone (layoutrouter/, Qt Core and gdstk): no window, no core.
function(qucs_add_router_test name)
  add_executable(${name} ${name}.cpp)
  target_link_libraries(${name} layoutrouter Qt6::Test)
  add_test(NAME ${name} COMMAND ${name})
  set_tests_properties(${name} PROPERTIES
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen;ASAN_OPTIONS=detect_leaks=0;UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1"
    TIMEOUT 900)
endfunction()

qucs_add_router_test(test_layout_router)
qucs_add_fem_test(test_fem_engine)
qucs_add_fem_test(test_optimizer_core)
qucs_add_fem_test(test_fem_optimize)
qucs_add_fem_test(test_fem_adapt)
qucs_add_fem_test(test_fem3_geometry)
qucs_add_fem_test(test_fem3_mesh)
qucs_add_fem_test(test_fem3_cad)
qucs_add_fem_test(test_fem3_fe)
qucs_add_fem_test(test_fem3_bands)
qucs_add_fem_test(test_fem3_solve)
# test_fem3_solid as two ctest entries, each its own 900 s: QUCS_TEST_PART 1
# its functions before largeDeformation, 2 it and those after (large
# deformation, hyperelasticity, plasticity, contact, Hertz's) - by their place
# in the test, its init(). Together past 900 s under ASan.
qucs_add_fem_test(test_fem3_solid)
qucs_add_fem_test(test_fem3_flow)
qucs_add_fem_test(test_fem3_acoustics)
set_property(TEST test_fem3_solid APPEND PROPERTY ENVIRONMENT "QUCS_TEST_PART=1")
add_test(NAME test_fem3_solid_nonlinear COMMAND test_fem3_solid)
set_tests_properties(test_fem3_solid_nonlinear PROPERTIES
  ENVIRONMENT "QT_QPA_PLATFORM=offscreen;ASAN_OPTIONS=detect_leaks=0;UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1;QUCS_TEST_PART=2"
  TIMEOUT 900)
# test_fem3_magnetic as two ctest entries, each its own 900 s: QUCS_TEST_PART 1
# its functions before magneticsInTimeSine, 2 it and those after (fields in
# time, the refusals) - by their place in the test, its init().
qucs_add_fem_test(test_fem3_magnetic)
set_property(TEST test_fem3_magnetic APPEND PROPERTY ENVIRONMENT "QUCS_TEST_PART=1")
add_test(NAME test_fem3_magnetic_time COMMAND test_fem3_magnetic)
set_tests_properties(test_fem3_magnetic_time PROPERTIES
  ENVIRONMENT "QT_QPA_PLATFORM=offscreen;ASAN_OPTIONS=detect_leaks=0;UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1;QUCS_TEST_PART=2"
  TIMEOUT 900)
# test_fem3_eddy as two ctest entries, each its own 900 s: QUCS_TEST_PART 1
# its functions before aDiscUnderARing, 2 it and those after (the disc, the
# fast sweep's and the heat's, each against exact solves) - by their place in
# the test, its init(), so that a function added lands in one. Together some
# 550 s under ASan on an idle M2 Ultra, past 900 beside other builds and on
# CI's slower runners.
qucs_add_fem_test(test_fem3_eddy)
set_property(TEST test_fem3_eddy APPEND PROPERTY ENVIRONMENT "QUCS_TEST_PART=1")
add_test(NAME test_fem3_eddy_sweep COMMAND test_fem3_eddy)
set_tests_properties(test_fem3_eddy_sweep PROPERTIES
  ENVIRONMENT "QT_QPA_PLATFORM=offscreen;ASAN_OPTIONS=detect_leaks=0;UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1;QUCS_TEST_PART=2"
  TIMEOUT 900)
# test_fem3_semiconductor as two ctest entries, each its own 2400 s:
# QUCS_TEST_PART 1 its functions before impactDrivingsAgainst2D, 2 it and
# those after (the impact drivings, the recovery, the MOS, the traps, the Hall
# bar, the light) - by their place in the test, its init(). (177 s alone on an
# M2 Ultra on 11 November, where the 2D suite takes 81 s alone and 462 s on
# CI's macOS runner: some 1010 s there by that rate. Together under ASan
# beside other builds 2,154 s of one 2,400 s limit on 30 November.)
qucs_add_fem_test(test_fem3_semiconductor)
set_property(TEST test_fem3_semiconductor APPEND PROPERTY ENVIRONMENT "QUCS_TEST_PART=1")
set_tests_properties(test_fem3_semiconductor PROPERTIES TIMEOUT 2400)
add_test(NAME test_fem3_semiconductor_2 COMMAND test_fem3_semiconductor)
set_tests_properties(test_fem3_semiconductor_2 PROPERTIES
  ENVIRONMENT "QT_QPA_PLATFORM=offscreen;ASAN_OPTIONS=detect_leaks=0;UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1;QUCS_TEST_PART=2"
  TIMEOUT 2400)
qucs_add_fem_test(test_fem3_devices)
qucs_add_fem_test(test_fem3_eme)
# (770 to 834 s of its 900 on CI's macOS runner on 10 November, Eigen's LU
# there for its cuts' modes.)
set_tests_properties(test_fem3_eme PROPERTIES TIMEOUT 1800)
qucs_add_fem_test(test_fem3_wave)
qucs_add_fem_test(test_fem3_var)
qucs_add_fem_test(test_fem3_rays)
qucs_add_fem_test(test_fem3_rf)
qucs_add_fem_test(test_fem3_wavetd)
qucs_add_fem_test(test_fem_amg)
qucs_add_fem_test(test_fem_sparse)
qucs_add_fem_test(test_fem_physics)
qucs_add_fem_test(test_fem_flow)
qucs_add_fem_test(test_fem_magnetics)
qucs_add_fem_test(test_fem_layout)
qucs_add_fem_test(test_fem_eme2d)
qucs_add_fem_test(test_fem_waves)
# (2056 s on CI's sanitized Debug at 3bf5821, its limit 900 times its scale
# of 3; an SOI wire's mode choices and a thermo-optic loss since - some 280 s
# sanitized here.)
set_tests_properties(test_fem_waves PROPERTIES TIMEOUT 1800)
qucs_add_fem_test(test_fem_semiconductor)
# (864 s and a timeout at 900 on CI's runners, 613 s on a sanitized Debug
# build at home: its contacts' currents, its examples. 4458 s of its 5400,
# 1800 times the scale of 3, on an EPYC 7763, the slowest runner CI has
# been given, in the runs to c6c7eb2.)
set_tests_properties(test_fem_semiconductor PROPERTIES TIMEOUT 2400)
qucs_add_fem_test(test_fem_rays)
qucs_add_fem_test(test_fem_modeoverlap)
qucs_add_fem_test(test_fem_photodiode_power)
qucs_add_fem_test(test_fem_mobility)
# (1050 s on a sanitized Debug build at home, ten of the semiconductors'
# tests beside it: strong light's circuits, slices, heat, hot carriers,
# noise and the avalanche diode's sweeps; CI's runners some twice that.)
set_tests_properties(test_fem_photodiode_power PROPERTIES TIMEOUT 1800)
qucs_add_fem_test(test_fem_quantum)
# (697 s on a sanitized Debug build at home, its k·p bands' tests the most:
# Eigen's complex solves unoptimized; each function under 130 s. 1660 s by
# 28dab4c, and past its 5400 s on CI's runners: its functions in two parts
# since - each its own limit, the two at once -, its init() skipping the
# other part's.)
set_tests_properties(test_fem_quantum PROPERTIES TIMEOUT 1800)
set_property(TEST test_fem_quantum APPEND PROPERTY ENVIRONMENT "QUCS_TEST_PART=1")
add_test(NAME test_fem_quantum_2 COMMAND test_fem_quantum)
set_tests_properties(test_fem_quantum_2 PROPERTIES
  ENVIRONMENT "QT_QPA_PLATFORM=offscreen;ASAN_OPTIONS=detect_leaks=0;UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1;QUCS_TEST_PART=2"
  TIMEOUT 1800)
# (The 8x8's and wurtzite's of their own: under the sanitizers each some
# minutes more than the quantum tests' room.)
qucs_add_fem_test(test_fem_exciton)
# (Its coupled excitons' dense solves: some 5 minutes under the sanitizers
# here.)
set_tests_properties(test_fem_exciton PROPERTIES TIMEOUT 1800)
qucs_add_fem_test(test_fem_kp8)
set_tests_properties(test_fem_kp8 PROPERTIES TIMEOUT 1800)
qucs_add_fem_test(test_fem_nitrides)
target_compile_definitions(test_fem_nitrides PRIVATE QUCS_TEST_DATA="${CMAKE_CURRENT_SOURCE_DIR}/data")
set_tests_properties(test_fem_nitrides PROPERTIES TIMEOUT 1800)
qucs_add_fem_test(test_fem_lumerical)
target_compile_definitions(test_fem_lumerical PRIVATE QUCS_TEST_DATA="${CMAKE_CURRENT_SOURCE_DIR}/data")
qucs_add_fem_test(test_fem_materials)
target_compile_definitions(test_fem_materials PRIVATE QUCS_TEST_DATA="${CMAKE_CURRENT_SOURCE_DIR}/data")
qucs_add_fem_test(test_fem_pde)
qucs_add_fem_test(test_fem_nernst)
qucs_add_fem_test(test_fem_acoustics)
qucs_add_fem_test(test_fem_displacement)
qucs_add_fem_test(test_fem_anisotropy)
# (CI's sanitized runner: 578 s with two solves of the lithium niobate devices, four now - each
# device's index at 0 and 10 V.)
set_tests_properties(test_fem_anisotropy PROPERTIES TIMEOUT 1800)
qucs_add_fem_test(test_fem_modulator)
# (2481 s of its 2700, 900 times the scale of 3, on an EPYC 7763, as the
# semiconductors' above.)
set_tests_properties(test_fem_modulator PROPERTIES TIMEOUT 1200)
qucs_add_fem_test(test_fem_resonator)
qucs_add_fem_test(test_fem_laser)
qucs_add_fem_test(test_fem_process)
# (It writes a layout with gdstk, a mask's layer to read; it reads the
# flow's insides - Clipper's polygons, the ions' moments.)
target_link_libraries(test_fem_process gdstk)
target_include_directories(test_fem_process SYSTEM PRIVATE ${CMAKE_SOURCE_DIR}/third_party/gdstk/external)
# (Sanitized here some 400 s - anneals on fine grids, two phase shifters'
# semiconductors -: CI's Debug some 2.5 times that.)
set_tests_properties(test_fem_process PROPERTIES TIMEOUT 1800)
qucs_add_fem_test(test_fem_crystal)
# (The crystal implant's Monte Carlo: its insides, Clipper's header with them.)
target_include_directories(test_fem_crystal SYSTEM PRIVATE ${CMAKE_SOURCE_DIR}/third_party/gdstk/external)
target_compile_definitions(test_fem_crystal PRIVATE QUCS_TEST_DATA="${CMAKE_CURRENT_SOURCE_DIR}/data")
# (630 to 670 s of its 900 on CI's macOS runner on 10 November: its Monte
# Carlo runs on three processors shared with two other tests.)
set_tests_properties(test_fem_crystal PROPERTIES TIMEOUT 1800)
# (Sanitized here some 800 s - the toy laser walked to 1.6 V, its threshold's
# cases, a reverse bias -: CI's Debug 2 to 2.5 times that, near 900 times its
# scale.)
set_tests_properties(test_fem_laser PROPERTIES TIMEOUT 1800)
qucs_add_fem_test(test_fem_optoelectronics)
# (Sanitized: some 500 s here, CI's Debug about 1.45 times that.)
set_tests_properties(test_fem_optoelectronics PROPERTIES TIMEOUT 1800)
qucs_add_fem_test(test_fem_devices)
# (Sanitized: some 17 minutes here, CI's Debug about 1.45 times that.)
set_tests_properties(test_fem_devices PROPERTIES TIMEOUT 3600)
# (Their peak footprints - the laser test's 2.4 GB, the resonator's 2.0, the
# quantum test's first part 1.3, the modulator's 1.2, the optoelectronics'
# 1.1 - two or three at once on CI's macOS runner of three processors and
# 7 GB: swapping, the VCSEL functions past their 300 s on 91450f4, the
# quantum test's split having moved the order the tests run in.
# One of them at a time there; elsewhere the room is
# enough.)
if(APPLE)
  set_property(TEST test_fem_laser test_fem_resonator test_fem_quantum test_fem_modulator test_fem_optoelectronics
               APPEND PROPERTY RESOURCE_LOCK fem_memory)
endif()
# (It writes a gzipped layout, and an OASIS one with gdstk, to read.)
find_package(ZLIB REQUIRED)
target_link_libraries(test_fem_layout gdstk ZLIB::ZLIB)
qucs_add_test(test_schematic_lifetime)
qucs_add_test(test_crash_reports)
qucs_add_test(test_build_commit)
add_dependencies(test_build_commit qucs-commit)   # (qucs_commit.h)
qucs_add_test(test_autosave)
qucs_add_test(test_loader)
qucs_add_test(test_simout)
qucs_add_test(test_build_all_va)
qucs_add_test(test_library_verilog_a)
qucs_add_test(test_project_libraries)
qucs_add_test(test_library_paths)
qucs_add_test(test_library_export)
# (the converter's Qucs library, when it is built here: its target comes later)
if(EXISTS ${CMAKE_SOURCE_DIR}/qucsator_rf/CMakeLists.txt)
  target_compile_definitions(test_library_export PRIVATE QUCSCONV="$<TARGET_FILE:qucsconv_rf>")
  add_dependencies(test_library_export qucsconv_rf)
endif()
# qucsator_rf on damaged netlists, and qucsconv_rf on damaged data and SPICE
# files: an error said, never a signal.
if(EXISTS ${CMAKE_SOURCE_DIR}/qucsator_rf/CMakeLists.txt)
  add_executable(test_qucsator_robustness test_qucsator_robustness.cpp)
  target_link_libraries(test_qucsator_robustness Qt6::Core Qt6::Test)
  target_compile_definitions(test_qucsator_robustness PRIVATE QUCSATOR="$<TARGET_FILE:qucsator_rf>"
                                                             QUCSCONV="$<TARGET_FILE:qucsconv_rf>")
  add_dependencies(test_qucsator_robustness qucsator_rf qucsconv_rf)
  add_test(NAME test_qucsator_robustness COMMAND test_qucsator_robustness)
  set_tests_properties(test_qucsator_robustness PROPERTIES
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen;ASAN_OPTIONS=detect_leaks=0;UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1"
    TIMEOUT 300)
endif()
qucs_add_test(test_text_doc_settings)
qucs_add_test(test_mouse_wheel)
qucs_add_test(test_text_editing)
qucs_add_test(test_settings_io)
qucs_add_test(test_drop_open)
qucs_add_test(test_project_scratch)
qucs_add_test(test_content_categories)
qucs_add_test(test_syntax_highlighting)
qucs_add_test(test_tuner_dock)
qucs_add_test(test_markdown_doc)
qucs_add_test(test_spreadsheet)
qucs_add_test(test_sheet_doc)
qucs_add_test(test_zip_doc)
qucs_add_test(test_layout_doc)
# The metal router in the application: Claude's route_* tools, the Route
# panel, and qucs-s --mcp-server over stdio.
qucs_add_test(test_layout_routing)
target_compile_definitions(test_layout_routing PRIVATE QUCS_BINARY="$<TARGET_FILE:${QUCS_NAME}>")
add_dependencies(test_layout_routing ${QUCS_NAME})
# What Claude is told of the pen's strokes on a layout, and its preview and
# edits.
qucs_add_test(test_pen_reading)
qucs_add_test(test_rf25_model)
qucs_add_test(test_rf25_layout)
qucs_add_test(test_rf25_optimize)
qucs_add_test(test_rf25_mesh)
qucs_add_test(test_rf25_green)
qucs_add_test(test_rf25_static)
qucs_add_test(test_rf25_sparams)
# (Dense solves of a few thousand cells, many of them: test_rf25_sparams ran
# past 900 s on CI's sanitized Debug at b62b55d, three times its 300, where
# it is some 150 s sanitized here - the runner's two shared processors.
# test_rf25_static is the same kind.)
set_tests_properties(test_rf25_static test_rf25_sparams PROPERTIES TIMEOUT 900)
qucs_add_test(test_rf25_inductance)
qucs_add_test(test_rf25_wave)
qucs_add_test(test_rf25_box)
qucs_add_test(test_rf25_farfield)
qucs_add_test(test_rf25_tdr)
qucs_add_test(test_rf25_fast)
qucs_add_test(test_rf25_dense)
# (Whether this build has Accelerate's LAPACK - not every macOS build has:
# -DQUCS_ACCELERATE_FRAMEWORK=OFF, as Linux's.)
if(APPLE AND QUCS_ACCELERATE_FRAMEWORK AND QUCS_ACCELERATE_NEW_LAPACK)
  target_compile_definitions(test_rf25_dense PRIVATE QUCS_TEST_ACCELERATE_LAPACK)
endif()
qucs_add_test(test_rf25_fullwave)
# (The same kind again, and a metal solved as its two faces twice the cells.
# Since 2 November a port's own path up from the ground has a
# via's vertical kernels, built at every frequency beside the horizontal
# ones: 1150 s sanitized here, its heaviest function 263 s - the two faces,
# whose ports' paths go up to both. CI's runner took 266 s at ac6ce8f, twice
# this machine's then, and at that rate the one entry would be past three
# quarters of its 900 times 3: its functions in two parts since, each its
# own limit and the two at once, its init() skipping the other part's -
# some 550 and 600 s here; 293 and 403 since the stack's tables are kept
# between solves, the same day. Three parts since 18 November: the first had
# grown to 2,686 s of its 2,700 on CI's runner, 2,640 processor-seconds
# sanitized here against the second's 22 - its heavy functions Release's -,
# and the three are some 940, 870 and 860; see the test's init().)
set_tests_properties(test_rf25_fullwave PROPERTIES TIMEOUT 900)
set_property(TEST test_rf25_fullwave APPEND PROPERTY ENVIRONMENT "QUCS_TEST_PART=1")
foreach(_qucs_part 2 3)
  add_test(NAME test_rf25_fullwave_${_qucs_part} COMMAND test_rf25_fullwave)
  set_tests_properties(test_rf25_fullwave_${_qucs_part} PROPERTIES
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen;ASAN_OPTIONS=detect_leaks=0;UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1;QUCS_CLAUDE=/nonexistent/claude;QUCS_GH=/nonexistent/gh;QUCS_TEST_PART=${_qucs_part}"
    TIMEOUT 900)
endforeach()
qucs_add_test(test_rf25_returns)
qucs_add_test(test_rf25_hfss)
qucs_add_test(test_rf25_export)
qucs_add_test(test_rf25_palace)
qucs_add_test(test_rf25_stack)
qucs_add_test(test_rf25_stack_drawing)
qucs_add_test(test_rf25_deembed)
qucs_add_test(test_rf25_adaptive)
qucs_add_test(test_rf25_dielectric)
qucs_add_test(test_rf25_trl)
# RF 2.5D fuzzed: random models and mutated model files through the tab's own
# solve - a short pass of a fixed seed here, long ones by QUCS_FUZZ_SECONDS
# (test_rf25_fuzz.cpp).
qucs_add_test(test_rf25_fuzz)
set_tests_properties(test_rf25_fuzz PROPERTIES TIMEOUT 900)
# (Each calibration solves three strips now, and shorter ones beside them
# where they disagree - a phase E check - and every strip's
# ports their paths up from the ground since G9's fix: 731 s sanitized here,
# its heaviest function 176 s, the long strips' four sets on 635 µm at 30
# GHz; 314 since a calibration's strips build one set of tables between
# them, kept between solves.)
set_tests_properties(test_rf25_deembed PROPERTIES TIMEOUT 900)
# (The loops' and the ended dielectrics' dense solves likewise: 23 and 15 s
# in Release, sanitized here some 360 s each with their heaviest functions
# skipped there, CI's Linux runner two or three times as long, past the
# 900 s that 300 times its scale gave the whole suite.)
set_tests_properties(test_rf25_inductance test_rf25_dielectric PROPERTIES TIMEOUT 900)
qucs_add_test(test_rf25_doc)
# (Its full-wave studies' ports have their paths up from the ground: 273 s
# sanitized here, past nine tenths of the 300 a test has unasked; at CI's
# runner's twice, some 545 s. 145 since the stack's tables are kept between
# solves; 159 with the kept solution, the equivalent circuit and the time
# left.)
set_tests_properties(test_rf25_doc PROPERTIES TIMEOUT 900)
qucs_add_test(test_rf25_measured)
# (A published measurement: a coplanar line's three strips, 4 to 8 mm long,
# at 10, 30 and 60 GHz - 166 s here in Release since its gaps are graded as
# the tab grades them, 38 s on the edges' one halving, which took 145 s on
# CI's macOS runner of three processors; there its function has 1800 s,
# twice the memory-heavy ones' below. Skipped under the sanitizers: its
# coarsest mesh at one frequency was still solving at QtTest's 300 s.)
set_tests_properties(test_rf25_measured PROPERTIES TIMEOUT 2400)
qucs_add_test(test_rf25_edge)
qucs_add_test(test_rf25_accuracy)
# (RF 2.5D against references that are not itself - 2D solves of each
# line's cross-section, a boundary-element solve, Palace and QFEM -: seven
# lines' strips full wave, each millimetres long, and a quasi-static line at
# three meshes. Skipped under the sanitizers, as the measured line is.)
set_tests_properties(test_rf25_accuracy PROPERTIES TIMEOUT 2400)
qucs_add_test(test_rf25_benchmarks)
# (RF 2.5D against published measurements, closed forms and filament sums,
# gathered where a build runs them all.
# Its spirals' and thick loop's loops skipped under the
# sanitizers, its quasi-static lines and plates run there.)
set_tests_properties(test_rf25_benchmarks PROPERTIES TIMEOUT 900)
qucs_add_test(test_long_lines)
qucs_add_test(test_multiphysics_doc)
qucs_add_test(test_multiphysics_optimize)
qucs_add_test(test_multiphysics_converge)
qucs_add_test(test_multiphysics3d_doc)
# (The pen's tests again at a device pixel ratio of 2, a Retina display's:
# the view's ids and depth are in device pixels, its strokes in the
# widget's - at 1 the two are alike, and a stroke read off the wrong
# pixels passes.)
add_test(NAME test_multiphysics3d_doc_pen_ratio2 COMMAND test_multiphysics3d_doc thePenDrawsOnTheModel thePenReadsWhatItMarks theRulerMeasures theRulerEdgeCases theRulerStartsOnTheCutsFace theRulerMeasuresOnASlice)
set_tests_properties(test_multiphysics3d_doc_pen_ratio2 PROPERTIES
  ENVIRONMENT "QT_QPA_PLATFORM=offscreen;QT_SCALE_FACTOR=2;ASAN_OPTIONS=detect_leaks=0;UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1;QUCS_CLAUDE=/nonexistent/claude;QUCS_GH=/nonexistent/gh"
  TIMEOUT 300)
qucs_add_test(test_multiphysics_view)
qucs_add_test(test_view3d)
# (The window's multiphysics end to end - every physics' examples solved:
# five minutes and more under the sanitizers on CI's runners, as the
# engine's tests. There 1131 to 2254 s of its 2700 (900 times the scale of
# 3) from 28dab4c to d3e35fe, its time growing with its functions and
# twice as long on a slow runner: 1200, room for a slow one's. Then 3251 s
# of that 3600 on an EPYC 7763, as the semiconductors' above.)
set_tests_properties(test_multiphysics_doc PROPERTIES TIMEOUT 1800)
# (a layout KLayout wrote, data/klayout_sample.oas: another program's OASIS)
target_compile_definitions(test_layout_doc PRIVATE QUCS_TEST_DATA="${CMAKE_CURRENT_SOURCE_DIR}/data")
# (Lumerical's files: data/lumerical_sample.py writes them - an MQW project
# of each crystal, a data file.)
target_compile_definitions(test_multiphysics_doc PRIVATE QUCS_TEST_DATA="${CMAKE_CURRENT_SOURCE_DIR}/data")
qucs_add_test(test_keyboard_move)
qucs_add_test(test_diagram_legend)
qucs_add_test(test_diagram_theme)
qucs_add_test(test_diagram_fonts)
qucs_add_test(test_rect3d_diagram)
qucs_add_test(test_dpl_page)
qucs_add_test(test_view_all)
qucs_add_test(test_simulation_console)
qucs_add_test(test_process_console)
qucs_add_test(test_panes)
qucs_add_test(test_binary_dataset)
qucs_add_test(test_shell_environment)
qucs_add_test(test_app_theme)
qucs_add_test(test_menu_buttons)
qucs_add_test(test_theme_switch)
qucs_add_test(test_status_bar)
qucs_add_test(test_net_highlight)
qucs_add_test(test_erc)
qucs_add_test(test_spice_options)
qucs_add_test(test_netlist_audit)
qucs_add_test(test_netlist_fixes)
qucs_add_test(test_symbol_image)
qucs_add_test(test_symbol_pins)
qucs_add_test(test_symbol_tools)

# Not a test: the driver scripts/ci/fuzz-simout.py runs over damaged
# simulator output (see simout_harness.cpp).
add_executable(simout_harness
  simout_harness.cpp
  ${QUCS_TEST_CORE_OBJECTS}
  ${CMAKE_CURRENT_SOURCE_DIR}/../qucs.qrc)
target_include_directories(simout_harness PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/..)
target_compile_definitions(simout_harness PRIVATE HAVE_CONFIG_H)
target_link_libraries(simout_harness ${QUCS_TEST_LINK_LIBRARIES})
qucs_add_test(test_simulator_modes)
qucs_add_test(test_component_search)
qucs_add_test(test_bias_labels)
qucs_add_test(test_ink)
qucs_add_test(test_subcircuit_dialog)
qucs_add_test(test_value_reading)
qucs_add_test(test_grid_setting)
qucs_add_test(test_font_settings)
qucs_add_test(test_toolbar_lock)
qucs_add_test(test_workspace_session)
qucs_add_test(test_marker_colors)
qucs_add_test(test_marker_notation)
qucs_add_test(test_graph_style)
qucs_add_test(test_system_open)
qucs_add_test(test_operating_point)
qucs_add_test(test_workspace_projects)
qucs_add_test(test_project_folders)
qucs_add_test(test_long_file_names)
qucs_add_test(test_claude_git)
qucs_add_test(test_git_integration)
qucs_add_test(test_git_robust)
# The git integration fuzzed: a short pass of a fixed seed here, long ones by
# QUCS_FUZZ_SECONDS (test_git_fuzz.cpp).
qucs_add_test(test_git_fuzz)
# How many git programs each of the windows' doings starts (test_git_perf.cpp).
qucs_add_test(test_git_perf)
qucs_add_test(test_verilog_a_components)
qucs_add_test(test_optimization)
qucs_add_test(test_ngopt)
qucs_add_test(test_ngstats)
qucs_add_test(test_ngsweep)
qucs_add_test(test_touchstone)
# (the command line's -n, run as a program)
target_compile_definitions(test_touchstone PRIVATE QUCS_BINARY="$<TARGET_FILE:${QUCS_NAME}>")
add_dependencies(test_touchstone ${QUCS_NAME})
qucs_add_test(test_graph_autocolor)
qucs_add_test(test_gui_monkey)
qucs_add_test(test_stress_findings)
qucs_add_test(test_large_schematics)
qucs_add_test(test_canvas_drawing)
# (macOS: the program links Accelerate weakly - its LU's and complex
# factorizations' symbols macOS 15.5's, the release built for 13.0: linked
# strongly, it would not start on an older macOS; multiphysics/CMakeLists.)
if(APPLE AND QUCS_ACCELERATE_FRAMEWORK)
  add_test(NAME test_macos_accelerate_weak
           COMMAND sh -c "otool -l \"$1\" | grep -A2 LC_LOAD_WEAK_DYLIB | grep -q Accelerate.framework && ! nm -m \"$1\" | grep '(from Accelerate)' | grep -vq 'weak external'"
                   check $<TARGET_FILE:${QUCS_NAME}>)
endif()
# (Its zoomed diagrams drawn at a device pixel ratio of 2, as on a Retina
# screen - QT_SCALE_FACTOR offscreen: the lines in sight taken in the
# widget's pixels, not the device's, passed over only there.)
add_test(NAME test_canvas_drawing_ratio2 COMMAND test_canvas_drawing aZoomedDiagramDrawsEveryLineInSight aPlotOfManyCurvesZoomsSmoothly
         aSlopeZoomedInKeepsItsSlope aCurveIsThinnedToADevicePixel)
set_tests_properties(test_canvas_drawing_ratio2 PROPERTIES
  ENVIRONMENT "QT_QPA_PLATFORM=offscreen;QT_SCALE_FACTOR=2;ASAN_OPTIONS=detect_leaks=0;UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1;QUCS_CLAUDE=/nonexistent/claude;QUCS_GH=/nonexistent/gh"
  TIMEOUT 300)
qucs_add_test(test_claude_code)
# The Claude Code panel fuzzed: a short pass of a fixed seed here, long ones by
# QUCS_FUZZ_SECONDS (test_claude_fuzz.cpp).
qucs_add_test(test_claude_fuzz)
qucs_add_test(test_claude_jobs)
# Running simulations: a tab closed while its document runs, the run kept going
# without it, found, stopped and brought back (test_running_jobs.cpp). Real
# solves of a 3D and an RF 2.5D model: minutes under the sanitizers.
qucs_add_test(test_running_jobs)
set_tests_properties(test_running_jobs PROPERTIES TIMEOUT 3600)
qucs_add_test(test_qucs_control)
# (731 s of its 900, 300 times the scale of 3, on an EPYC 7763, as the
# semiconductors' above.)
set_tests_properties(test_qucs_control PROPERTIES TIMEOUT 600)
# The Tools menu's programs as Claude's tools (their --json): built first
# (the top CMakeLists.txt, once they are known).
qucs_add_test(test_wishlist_tools)
# More of the MCP tools (test_mcp_wishlist.cpp).
qucs_add_test(test_mcp_wishlist)
# (Its mesh refinements - fem_converge solving at finer meshes - ran past
# 900 s on CI's sanitized Debug at b62b55d; some 220 s sanitized here.)
set_tests_properties(test_mcp_wishlist PROPERTIES TIMEOUT 900)
qucs_add_test(test_file_browser)
qucs_add_test(test_file_browser_drop)
qucs_add_test(test_file_browser_tabs)
qucs_add_test(test_new_paintings)
qucs_add_test(test_dataset)
qucs_add_test(test_data_import)
target_compile_definitions(test_data_import PRIVATE QUCS_TEST_DATA="${CMAKE_CURRENT_SOURCE_DIR}/data")
qucs_add_test(test_data_export)
if(TARGET Qt6::Pdf AND QUCS_PDF_VIEWER)
  qucs_add_test(test_pdf_viewer)
  # The plot digitizer's engine alone: no window, no core of the application.
  add_executable(test_plot_digitizer test_plot_digitizer.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/sanitizer_options.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../pdfvector.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../plotdigitizer.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../plotdigitizer_trace.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../plotdigitizer_raster.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../zipfile.cpp)
  target_include_directories(test_plot_digitizer PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/..)
  target_compile_definitions(test_plot_digitizer PRIVATE QUCS_REPO_PDF="${CMAKE_CURRENT_SOURCE_DIR}/../python/qucs-py/test1dat.pdf")
  target_link_libraries(test_plot_digitizer Qt6::Core Qt6::Gui Qt6::Pdf Qt6::Test)
  add_test(NAME test_plot_digitizer COMMAND test_plot_digitizer)
  # (900: under the sanitizers some 7 minutes since the fuzzer's rounds that
  # found a bug are replayed.)
  set_tests_properties(test_plot_digitizer PROPERTIES
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen;ASAN_OPTIONS=detect_leaks=0;UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1"
    TIMEOUT 900)
  # In the program: Claude's tools, over stdio too, and the viewer's panel.
  qucs_add_test(test_plot_digitizer_app)
  target_compile_definitions(test_plot_digitizer_app PRIVATE QUCS_BINARY="$<TARGET_FILE:${QUCS_NAME}>")
  add_dependencies(test_plot_digitizer_app ${QUCS_NAME})
endif()
if(QUCS_GPU_VIEW_ON)
  # (The GPU's check, on the machine's own platform in a process of its own.)
  qucs_add_test(test_gpu_probe)
endif()
qucs_add_test(test_image_doc)
qucs_add_test(test_pptx_doc)
qucs_add_test(test_docx_doc)
qucs_add_test(test_xml_doc)
qucs_add_test(test_histogram_diagram)
qucs_add_test(test_stacked_diagram)
qucs_add_test(test_diagram_tools)
qucs_add_test(test_prbs_eye)
qucs_add_test(test_scale_and_memory)
qucs_add_test(test_graphics_export)
qucs_add_test(test_osdi_selection)
qucs_add_test(test_number_format)
qucs_add_test(test_component_symbols)
qucs_add_test(test_python_doc)
qucs_add_test(test_python_tools)
# (qucs.simulate() runs the program itself; the sample schematic of python/.)
target_compile_definitions(test_python_tools PRIVATE QUCS_BINARY="$<TARGET_FILE:${QUCS_NAME}>"
  QUCS_PYTHON_SOURCE="${CMAKE_CURRENT_SOURCE_DIR}/../python")
add_dependencies(test_python_tools ${QUCS_NAME})
qucs_add_test(test_python_ide)
qucs_add_test(test_python_extras)
target_compile_definitions(test_system_open PRIVATE QUCS_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
if(APPLE)
  target_compile_definitions(test_system_open PRIVATE
    QUCS_BUNDLE_INFO_PLIST="$<TARGET_BUNDLE_CONTENT_DIR:${QUCS_NAME}>/Info.plist")
endif()
qucs_add_test(test_quiet_start)
qucs_add_test(test_mcp_server)
# (Its last case runs the program itself: qucs-s --mcp-server.)
# (And a layout of the test data to open.)
target_compile_definitions(test_mcp_server PRIVATE QUCS_BINARY="$<TARGET_FILE:${QUCS_NAME}>"
                                                   QUCS_TEST_DATA="${CMAKE_CURRENT_SOURCE_DIR}/data")
add_dependencies(test_mcp_server ${QUCS_NAME})

# Every argument a Claude tool reads is in its schema, and the other way
# round: CI's first step, here too (a tool's dispatch changed into a block
# once, and only CI saw that the check no longer found its handler).
set(QUCS_TOOL_ARGUMENTS_CHECK "${CMAKE_SOURCE_DIR}/../scripts/ci/check-tool-arguments.py")
find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_Interpreter_FOUND AND EXISTS "${QUCS_TOOL_ARGUMENTS_CHECK}")
  add_test(NAME check_tool_arguments COMMAND Python3::Interpreter "${QUCS_TOOL_ARGUMENTS_CHECK}")
endif()
# And no list of one list written as QJsonArray{QJsonArray{...}}: a copy to
# Apple's newer clang (CI's), a nesting to the others.
set(QUCS_JSON_NESTING_CHECK "${CMAKE_SOURCE_DIR}/../scripts/ci/check-json-nesting.py")
if(Python3_Interpreter_FOUND AND EXISTS "${QUCS_JSON_NESTING_CHECK}")
  add_test(NAME check_json_nesting COMMAND Python3::Interpreter "${QUCS_JSON_NESTING_CHECK}")
endif()
# And no vendor's project, script or data file (Ansys's examples stay out of
# the repository; ours are the test data's, each its generator's), no
# vendor's copyright line.
set(QUCS_THIRD_PARTY_CHECK "${CMAKE_SOURCE_DIR}/../scripts/ci/check-third-party.py")
if(Python3_Interpreter_FOUND AND EXISTS "${QUCS_THIRD_PARTY_CHECK}")
  add_test(NAME check_third_party COMMAND Python3::Interpreter "${QUCS_THIRD_PARTY_CHECK}")
endif()

# A slow machine's room: each test's TIMEOUT and QtTest's limit on one test
# function (300 s by default) times QUCS_TEST_TIMEOUT_SCALE. CI's sanitized
# Debug job sets it: from October 2026 its runners took twice the time on
# the same image and compiler (test_fem_pde 144 s, then 294), and tests
# under their limits on a quiet runner timed out.
set(QUCS_TEST_TIMEOUT_SCALE 1 CACHE STRING "Each test's TIMEOUT and QtTest's function limit multiplied by this (a whole number)")
if(NOT QUCS_TEST_TIMEOUT_SCALE EQUAL 1)
  math(EXPR _qucs_function_ms "300000 * ${QUCS_TEST_TIMEOUT_SCALE}")
  get_property(_qucs_tests DIRECTORY PROPERTY TESTS)
  foreach(_qucs_test IN LISTS _qucs_tests)
    get_test_property(${_qucs_test} TIMEOUT _qucs_timeout)
    if(_qucs_timeout)
      math(EXPR _qucs_timeout "${_qucs_timeout} * ${QUCS_TEST_TIMEOUT_SCALE}")
      set_tests_properties(${_qucs_test} PROPERTIES TIMEOUT ${_qucs_timeout})
    endif()
    set_property(TEST ${_qucs_test} APPEND PROPERTY ENVIRONMENT "QTEST_FUNCTION_TIMEOUT=${_qucs_function_ms}")
    # (And the scale itself, for the waits a test sets: test_scale.h.)
    set_property(TEST ${_qucs_test} APPEND PROPERTY ENVIRONMENT "QUCS_TEST_SCALE=${QUCS_TEST_TIMEOUT_SCALE}")
  endforeach()
endif()
# (On macOS the memory-heavy tests above run one at a time, but beside the
# others, and on CI's runner of three processors their solves are some 15
# times as slow as on a workstation's many: the VCSEL example's two
# functions 200 to 300 s there, 14 s here - QtTest's 300 s left them no
# room, and 34e9659's run went red by one (the gain table's ends). Their
# functions 900 s there, three times the default, a hang still ended by the
# test's TIMEOUT of 900 s or more; and appended after the scale's, its value
# when larger.)
if(APPLE)
  math(EXPR _qucs_memory_ms "300000 * ${QUCS_TEST_TIMEOUT_SCALE}")
  if(_qucs_memory_ms LESS 900000)
    set(_qucs_memory_ms 900000)
  endif()
  set_property(TEST test_fem_laser test_fem_resonator test_fem_quantum test_fem_modulator test_fem_optoelectronics
               APPEND PROPERTY ENVIRONMENT "QTEST_FUNCTION_TIMEOUT=${_qucs_memory_ms}")
  # (And the RF solver's measured line, one function of long solves: twice
  # that.)
  math(EXPR _qucs_measured_ms "2 * ${_qucs_memory_ms}")
  set_property(TEST test_rf25_measured test_rf25_accuracy APPEND PROPERTY ENVIRONMENT "QTEST_FUNCTION_TIMEOUT=${_qucs_measured_ms}")
  # (Before macOS 26 - CI's runner has 15 - complex systems are factorized
  # by Eigen's LU, on one thread: the eigenmode expansion's cuts. Its threads
  # function went past QtTest's 300 s there on v27.0.9's tag run, split
  # since, its heaviest half 98 s by Eigen's LU on an M2 Ultra. The same
  # 900 s as the tests above. test_rf25_fullwave's thick comb (its second
  # part then, its third since 18 November), given it too, swapped for 800 s and more on the runner: left out where Eigen's LU
  # is, its 300 s again.)
  set_property(TEST test_fem3_eme APPEND PROPERTY ENVIRONMENT "QTEST_FUNCTION_TIMEOUT=${_qucs_memory_ms}")
endif()
# (The toy laser's threshold cases - three walks to 1.4 V and more, one of
# them failing on purpose, halved to 10 µV and tried again from rest - some
# 300 s sanitized here; CI's sanitized Debug runner twice that or so, and a
# slow one past QtTest's 900 s there (d3e35fe's run, its tests 188 minutes
# where 953c8c9's took 90). The laser test's functions twice the scale's,
# within its TIMEOUT; on macOS 900 s at least, as above. The devices' test's
# likewise: a MOSFET's three solves, 150 s sanitized here, some 470 s by the
# rate of the functions before them on an EPYC 7763, went past that 900 on
# c6c7eb2's tag run and not on its main run, the same build on the same
# processor, with the RF tests beside them on both. The avalanche's function,
# as long here, and the ionizations', longer, are as near. The 3D
# semiconductor suite's comparisons with the 2D solver too: its models' 65 s
# alone on an M2 Ultra, its impact ionization's drivings' 47 - some 370 and
# 270 s on CI's macOS runner by the 2D suite's rate, past QtTest's 300 or
# near it.)
math(EXPR _qucs_long_function_ms "600000 * ${QUCS_TEST_TIMEOUT_SCALE}")
if(APPLE AND _qucs_long_function_ms LESS 900000)
  set(_qucs_long_function_ms 900000)
endif()
set_property(TEST test_fem_laser test_fem_devices test_fem3_semiconductor test_fem3_semiconductor_2
             APPEND PROPERTY ENVIRONMENT "QTEST_FUNCTION_TIMEOUT=${_qucs_long_function_ms}")
