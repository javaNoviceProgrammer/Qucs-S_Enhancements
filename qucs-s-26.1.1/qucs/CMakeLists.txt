# To have CMake pick a Qt installation of your choice that won't be found
# automatically, set the CMAKE_PREFIX_PATH environment variable.
# For example: "export CMAKE_PREFIX_PATH=/usr/local/trolltech/qt4.3.5"
#
# You can change the install location by
# running cmake like this:
#   mkdir build; cd build
#   cmake .. -DCMAKE_INSTALL_PREFIX=/new/install/prefix
#
# By default, the prefix is "/usr/local"

PROJECT(qucs-s CXX)
CMAKE_MINIMUM_REQUIRED(VERSION 3.10)
cmake_policy(VERSION 3.10)

SET(QUCS_NAME "${PROJECT_NAME}")

# use top VERSION file
file (STRINGS ${PROJECT_SOURCE_DIR}/../VERSION QUCS_VERSION)

if(DEFINED CI_VERSION)
    set(PROJECT_VERSION "${CI_VERSION}")
else()
    set(PROJECT_VERSION "${QUCS_VERSION}")
endif()

message(STATUS "Configuring ${PROJECT_NAME} (GUI): VERSION ${PROJECT_VERSION}")

set(PROJECT_VENDOR "Qucs team. This program is licensed under the GNU GPL")
set(PROJECT_COPYRIGHT_YEAR "2014")
set(PROJECT_DOMAIN_FIRST "qucs")
set(PROJECT_DOMAIN_SECOND "org")

# If Git hash not defined, try to define it
#IF(NOT GIT)
#  IF(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/../../.git )
#    FIND_PACKAGE(Git)
#    # Get the latest abbreviated commit hash of the working branch
#    execute_process(
#      COMMAND ${GIT_EXECUTABLE} log --pretty=format:%h -n 1u
#      WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
#      OUTPUT_VARIABLE GIT_COMMIT_HASH
#    )
#    set(GIT ${GIT_COMMIT_HASH})
#    message(STATUS "Found Git repository, last commit hash: ${GIT}")
#  ENDIF()
#ENDIF()

if(UNIX AND NOT APPLE)
  #string(TOLOWER ${PROJECT_NAME} PROJECT_NAME_LOWERCASE)
  #set(BIN_INSTALL_DIR "bin")
  #set(DOC_INSTALL_DIR "share/doc/${PROJECT_NAME_LOWERCASE}/")
else()
  #set(BIN_INSTALL_DIR ".")
  #set(DOC_INSTALL_DIR ".")
endif()

#
add_compile_definitions(HAVE_CONFIG_H)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

find_package(Qt6 REQUIRED COMPONENTS Core Gui Widgets Svg SvgWidgets Xml PrintSupport)
# Qt's PDF module, when there is one: PDF documents open in a tab of Qucs-S
# (pdfdoc.h); without it they open in the system's viewer.
option(QUCS_PDF_VIEWER "Open PDF documents in Qucs-S itself, with Qt's PDF module" ON)
if(QUCS_PDF_VIEWER)
  find_package(Qt6 QUIET COMPONENTS Pdf)
endif()
if(QUCS_PDF_VIEWER AND Qt6Pdf_FOUND)
  message(STATUS "PDF viewer: on (Qt PDF ${Qt6Pdf_VERSION})")
  add_compile_definitions(QUCS_HAVE_QTPDF)
else()
  message(STATUS "PDF viewer: off - no Qt PDF module; PDF documents open in the system's viewer")
endif()
# Qt's JavaScript engine (the Qml module), when there is one: Claude's
# run_script tool (qucscontrol_script.cpp); without it the tool is not
# offered.
option(QUCS_SCRIPTING "Claude's run_script tool, with Qt's JavaScript engine (Qt Qml)" ON)
if(QUCS_SCRIPTING)
  find_package(Qt6 QUIET COMPONENTS Qml)
endif()
if(QUCS_SCRIPTING AND Qt6Qml_FOUND)
  message(STATUS "Scripting (run_script): on (Qt Qml ${Qt6Qml_VERSION})")
  add_compile_definitions(QUCS_HAVE_QML)
else()
  message(STATUS "Scripting (run_script): off - no Qt Qml module")
endif()
# Qt's RHI (Metal on macOS, Direct3D on Windows, OpenGL elsewhere): the
# viewers drawn by the GPU when chosen - the PDF viewer, the Markdown
# preview, the layout viewer, the multiphysics Graphics view (rhicanvas.h).
# QRhiWidget is Qt 6.7's; the RHI's headers Qt's GUI private module's. The
# shaders are compiled beforehand (shaders/*.qsb, scripts/compile-shaders.sh):
# no Qt Shader Tools needed. Without it the CPU draws them all.
option(QUCS_GPU_VIEW "Draw the viewers with the GPU where chosen (Qt's RHI)" ON)
if(QUCS_GPU_VIEW AND Qt6_VERSION VERSION_GREATER_EQUAL 6.7)
  # (Its private module asked for knowingly: the RHI's API is Qt's
  # "semi-public" one, its headers there.)
  set(QT_NO_PRIVATE_MODULE_WARNING ON)
  find_package(Qt6 QUIET COMPONENTS GuiPrivate)
endif()
if(QUCS_GPU_VIEW AND Qt6_VERSION VERSION_GREATER_EQUAL 6.7 AND TARGET Qt6::GuiPrivate)
  message(STATUS "Viewers on the GPU: available (Qt's RHI, Qt ${Qt6_VERSION})")
  add_compile_definitions(QUCS_GPU_VIEW)
  set(QUCS_GPU_VIEW_ON TRUE)
else()
  message(STATUS "Viewers on the GPU: off - no Qt RHI (Qt 6.7 and its GUI private module); the CPU draws them")
  set(QUCS_GPU_VIEW_ON FALSE)
endif()
include_directories(
      ${Qt6Core_INCLUDE_DIRS}
      ${Qt6Widgets_INCLUDE_DIRS}
      ${Qt6Svg_INCLUDE_DIRS}
      ${Qt6SvgWidgets_INCLUDE_DIRS}
      ${Qt6Xml_INCLUDE_DIRS}
      ${Qt6PrintSupport_INCLUDE_DIRS}
      )


#MESSAGE("QT_INCLUDES=[${QT_INCLUDES}]")
#MESSAGE("QT_LIBRARIES=[${QT_LIBRARIES}]")
# configure the header config.h
CONFIGURE_FILE (
    "${PROJECT_SOURCE_DIR}/../config.h.cmake"
    "${PROJECT_BINARY_DIR}/config.h"
)

INCLUDE_DIRECTORIES("${PROJECT_BINARY_DIR}")

# The commit the build is of (qucs_commit.h, QUCS_COMMIT), written at every
# build and only when it changed (cmake/commit.cmake): in config.h, read when
# the tree was configured, it named that commit long after. GIT (-DGIT) is
# taken where the source tree has no repository.
add_custom_target(qucs-commit
    COMMAND ${CMAKE_COMMAND} "-DSOURCE_DIR=${CMAKE_SOURCE_DIR}" "-DFALLBACK=${GIT}"
            "-DOUTPUT=${PROJECT_BINARY_DIR}/qucs_commit.h" -P "${CMAKE_SOURCE_DIR}/cmake/commit.cmake"
    BYPRODUCTS "${PROJECT_BINARY_DIR}/qucs_commit.h"
    VERBATIM)

set(CMAKE_AUTOUIC ON)
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)

set(QT_VERSION ${Qt6Core_VERSION})

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if (CMAKE_BUILD_TYPE STREQUAL "Debug")
    if (CMAKE_CXX_COMPILER_ID STREQUAL "MSVC")
        add_compile_definitions(_CRT_SECURE_NO_WARNINGS _SCL_SECURE_NO_WARNINGS)
        add_compile_options(/permissive- /Zc:__cplusplus /Zc:preprocessor /MP /Od /vmg)
        add_compile_options(/wd4244 /wd4267 /wd4312)
    else()
        add_compile_options(-Wall -Wextra -O0 -g)
        if (CMAKE_CXX_COMPILER_ID MATCHES "^AppleClang$|^Clang$")
            add_compile_options(-Wno-ignored-attributes
                -Wno-inconsistent-missing-override -Wno-overloaded-virtual)
        endif()
    endif()
elseif(CMAKE_BUILD_TYPE STREQUAL "Release")
    if (CMAKE_CXX_COMPILER_ID STREQUAL "MSVC")
        add_compile_definitions(_CRT_SECURE_NO_WARNINGS _SCL_SECURE_NO_WARNINGS)
        string(REGEX REPLACE "/W1" "/w" CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS}")
        add_compile_options(/permissive- /Zc:__cplusplus /Zc:preprocessor /MP /vmg)
        add_link_options(/OPT:REF /OPT:ICF)
    else()
        # Warnings used to be switched off entirely (-w) in release builds,
        # hiding e.g. uninitialised reads. Keep them visible; the two
        # clang-only categories below are cosmetic and drown everything else.
        add_compile_options(-Wall -Wextra)
        if (CMAKE_CXX_COMPILER_ID MATCHES "^AppleClang$|^Clang$")
            add_compile_options(-Wno-ignored-attributes
                -Wno-inconsistent-missing-override -Wno-overloaded-virtual)
        endif()
    endif()
endif()

INCLUDE_DIRECTORIES(
  ${PROJECT_SOURCE_DIR}
  #${qucs_SOURCE_DIR}/bitmaps ->no sources here
  ${PROJECT_SOURCE_DIR}/components
  ${PROJECT_SOURCE_DIR}/diagrams
  ${PROJECT_SOURCE_DIR}/dialogs
  ${PROJECT_SOURCE_DIR}/geometry
  #${qucs_SOURCE_DIR}/octave ->no sources here
  ${PROJECT_SOURCE_DIR}/paintings
  ${PROJECT_SOURCE_DIR}/third_party
  )

#ADD_SUBDIRECTORY( bitmaps ) -> added as resources
ADD_SUBDIRECTORY( qt3_compat )
ADD_SUBDIRECTORY( components )
ADD_SUBDIRECTORY( magnetics )
ADD_SUBDIRECTORY( multiphysics )
ADD_SUBDIRECTORY( layoutrouter )
ADD_SUBDIRECTORY( diagrams )
ADD_SUBDIRECTORY( dialogs )
ADD_SUBDIRECTORY( geometry )
ADD_SUBDIRECTORY( octave )
ADD_SUBDIRECTORY( python )
ADD_SUBDIRECTORY( paintings )
ADD_SUBDIRECTORY( extsimkernels )
ADD_SUBDIRECTORY( spicecomponents )

SET(QUCS_SRCS
  claudejobs.cpp claudejobswindow.cpp qucscontrol_jobs.cpp
  simulationruns.cpp fullspeed.cpp qucs_runs.cpp
  qucscontrol_digitizer.cpp
  element.cpp	octave_window.cpp	qucsdoc.cpp
  textdoc.cpp  markdowndoc.cpp  pythondoc.cpp  pythonassist.cpp  pythonedit.cpp  pythonrun.cpp  pythonviews.cpp  qucs_python.cpp  qucs_git.cpp  sheetdoc.cpp  spreadsheet.cpp  zipfile.cpp svgguard.cpp  zipdoc.cpp  layout.cpp  layerstyles.cpp  layoutdoc.cpp  columnwidths.cpp  rf25/rf25_model.cpp  rf25/rf25_layout.cpp  rf25/rf25_mesh.cpp  rf25/rf25_green.cpp  rf25/rf25_static.cpp  rf25/rf25_sparams.cpp  rf25/rf25_inductance.cpp  rf25/rf25_wave.cpp  rf25/rf25_box.cpp  rf25/rf25_fullwave.cpp  rf25/rf25_currents.cpp  rf25/rf25_farfield.cpp  rf25/rf25_bondwire.cpp  rf25/rf25_tdr.cpp  rf25/rf25_dense.cpp  rf25/rf25_openblas.cpp  rf25/rf25_deembed.cpp  rf25/rf25_adaptive.cpp  rf25/rf25_dielectric.cpp  rf25/rf25_edge.cpp  rf25/rf25_trl.cpp  rf25/rf25_solve.cpp  rf25/rf25_optimize.cpp  rf25/rf25_fast.cpp  rf25/rf25_kept.cpp  rf25/rf25_circuit.cpp  rf25/rf25_edb.cpp  rf25/rf25_hfss.cpp  rf25/rf25_hfss_import.cpp  rf25/rf25_export.cpp  rf25/rf25_palace.cpp  rf25/rf25_stackfile.cpp  rf25/rf25_stackdrawing.cpp  rf25doc.cpp  rf25doc_draw.cpp  rf25analysis.cpp  rf25panel.cpp  qucs_rf25.cpp  multiphysicsview.cpp  multiphysicsdoc.cpp multiphysicsoptimization.cpp  multiphysicspanel.cpp  multiphysicssettings.cpp  rf25settings.cpp  gpurendering.cpp  qucs_multiphysics.cpp  view3d.cpp  multiphysics3ddoc.cpp  multiphysics3dpanel.cpp  qucs_multiphysics3d.cpp  imagedoc.cpp  pptx.cpp  pptxdoc.cpp  docx.cpp  docxdoc.cpp  main.cpp	schematic.cpp
  multiphysicsconvergence.cpp
  mnemo.cpp	qucs.cpp healer.cpp conductor_index.cpp claudecode.cpp mcpserver.cpp mcpstdio.cpp claudecodepanel.cpp claudegitbar.cpp gitstatus.cpp gitrepo.cpp gitgraph.cpp githistory.cpp gitui.cpp schematicdiff.cpp xmlmodel.cpp xmldoc.cpp claudecodetabs.cpp claudehistory.cpp mathtypeset.cpp qucscontrol.cpp qucscontrol_results.cpp qucscontrol_paintings.cpp qucscontrol_design.cpp qucscontrol_resources.cpp qucscontrol_text.cpp qucscontrol_ui.cpp qucscontrol_console.cpp qucscontrol_settings.cpp qucscontrol_watch.cpp qucscontrol_input.cpp qucscontrol_help.cpp qucscontrol_script.cpp qucscontrol_ngspice.cpp qucscontrol_libraries.cpp qucscontrol_git.cpp qucscontrol_xml.cpp qucscontrol_fem.cpp qucscontrol_synthesis.cpp qucscontrol_layout.cpp qucscontrol_router.cpp qucscontrol_layoutedit.cpp layoutedit.cpp layoutnet.cpp layoutrouting.cpp layoutrouterpanel.cpp  qucscontrol_rf25.cpp qucscontrol_pptx.cpp qucscontrol_docx.cpp qucscontrol_showschematic.cpp qucscontrol_picture.cpp dataset.cpp datasetfile.cpp eyeanalysis.cpp prbssource.cpp textplacement.cpp dataimport.cpp dataexport.cpp simulatorlog.cpp filebrowser.cpp namefilter.cpp
  qucscontrol_fem_adapt.cpp
  module.cpp	schematic_element.cpp	wire.cpp schematic_render.cpp
  mouseactions.cpp qucs_actions.cpp	qucs_panes.cpp qucs_workspace.cpp workspacesession.cpp schematic_file.cpp
  wirelabel.cpp node.cpp qucs_init.cpp
  syntax.cpp misc.cpp messagedock.cpp simulationconsole.cpp processconsole.cpp
  settings.cpp
  imagewriter.cpp printerwriter.cpp projectView.cpp
  symbolwidget.cpp wire_planner.cpp
  qucsshortcutmanager.cpp globals.cpp settingsio.cpp textcodec.cpp links.cpp
  autosave.cpp crashhandler.cpp shellenvironment.cpp apptheme.cpp designedstyle.cpp statusbar.cpp elidedlabel.cpp erc.cpp
  embeddedimage.cpp componentsearch.cpp findbar.cpp biaslabels.cpp probe.cpp spectrum.cpp cursorvalues.cpp ltspiceimport.cpp ink.cpp markup.cpp datadisplay.cpp strokeshape.cpp layoutstrokes.cpp multiphysicsstrokes.cpp levelofdetail.cpp valuereading.cpp
  systemopen.cpp oppoint.cpp workspace.cpp vamodule.cpp optimization.cpp ngoptimize.cpp
  ngstatistics.cpp ngsweep.cpp
  exportdevices.cpp graphicsexport.cpp osdiselection.cpp projectlibraries.cpp numberformat.cpp
)

SET(QUCS_HDRS
element.h
dataimport.h
dataexport.h
embeddedimage.h
componentsearch.h
findbar.h
biaslabels.h
probe.h
spectrum.h
cursorvalues.h
ltspiceimport.h
ink.h
markup.h
datadisplay.h
levelofdetail.h
valuereading.h
systemopen.h
oppoint.h
workspace.h
gitstatus.h
gitrepo.h
gitgraph.h
githistory.h
schematicdiff.h
gitui.h
xmlmodel.h
xmldoc.h
claudegitbar.h
claudejobs.h
claudejobswindow.h
simulationruns.h
fullspeed.h
vamodule.h
optimization.h
ngoptimize.h
ngstatistics.h
ngsweep.h
exportdevices.h
graphicsexport.h
osdiselection.h
projectlibraries.h
numberformat.h
conductor.h
healer.h
main.h
messagedock.h
simulationconsole.h
processconsole.h
shellenvironment.h
apptheme.h
designedstyle.h
statusbar.h
elidedlabel.h
erc.h
misc.h
mnemo.h
module.h
mouseactions.h
node.h
octave_window.h
qucs.h
qucsdoc.h
qucsshortcutmanager.h
schematic.h
settings.h
syntax.h
symbolwidget.h
textdoc.h
markdowndoc.h
pythondoc.h
pythonrun.h
pythonviews.h
sheetdoc.h
zipdoc.h
layout.h
layoutdoc.h
layoutrouting.h
layoutrouterpanel.h
multiphysicsview.h
multiphysicsdoc.h
multiphysicsoptimization.h
multiphysicsconvergence.h
multiphysicspanel.h
multiphysicssettings.h
gpurendering.h
imagedoc.h
pptx.h
pptxdoc.h
docx.h
docxdoc.h
spreadsheet.h
zipfile.h
wire.h
wirelabel.h
wire_planner.h
autosave.h
crashhandler.h
settingsio.h
textcodec.h
links.h
namefilter.h
  datasetfile.h
qucs_assert.h
)

#
# files that have Q_OBJECT need to be MOC'ed
#
SET(QUCS_MOC_HDRS
  octave_window.h
  systemopen.h
  qucs.h
  schematic.h
  textdoc.h
  markdowndoc.h
  pythondoc.h
  pythonrun.h
  pythonviews.h
  sheetdoc.h
  zipdoc.h
  layoutdoc.h
  layoutrouting.h
  layoutrouterpanel.h
  multiphysicsview.h
  multiphysicsdoc.h
  multiphysicsoptimization.h
  multiphysicsconvergence.h
  multiphysicspanel.h
  multiphysicssettings.h
  imagedoc.h
  pptxdoc.h
  docxdoc.h
  gitrepo.h
  githistory.h
  gitui.h
  xmldoc.h
  messagedock.h
  simulationconsole.h
  processconsole.h
  projectView.h
  symbolwidget.h
  findbar.h
)

# headers that need to be moc'ed
# generate rules for building source files from bitmap resources
SET(RESOURCES qucs.qrc)
Qt6_WRAP_CPP( QUCS_MOC_SRCS ${QUCS_MOC_HDRS} )
Qt6_ADD_RESOURCES(RESOURCES_SRCS ${RESOURCES})

if(UNIX AND NOT APPLE)

    SET(ICON16 bitmaps/hicolor/16x16/apps/${QUCS_NAME}.png )
    SET(ICON22 bitmaps/hicolor/22x22/apps/${QUCS_NAME}.png )
    SET(ICON32 bitmaps/hicolor/32x32/apps/${QUCS_NAME}.png )
    SET(ICON48 bitmaps/hicolor/48x48/apps/${QUCS_NAME}.png )
    SET(ICON64 bitmaps/hicolor/64x64/apps/${QUCS_NAME}.png )
    SET(ICON128 bitmaps/hicolor/128x128/apps/${QUCS_NAME}.png )
    SET(ICON256 bitmaps/hicolor/256x256/apps/${QUCS_NAME}.png )
    SET(ICON512 bitmaps/hicolor/512x512/apps/${QUCS_NAME}.png )
    SET(ICONsc bitmaps/hicolor/scalable/apps/${QUCS_NAME}.svg )

    INSTALL( FILES ${ICON16} DESTINATION ${CMAKE_INSTALL_PREFIX}/share/icons/hicolor/16x16/apps)
    INSTALL( FILES ${ICON22} DESTINATION ${CMAKE_INSTALL_PREFIX}/share/icons/hicolor/22x22/apps)
    INSTALL( FILES ${ICON32} DESTINATION ${CMAKE_INSTALL_PREFIX}/share/icons/hicolor/32x32/apps)
    INSTALL( FILES ${ICON48} DESTINATION ${CMAKE_INSTALL_PREFIX}/share/icons/hicolor/48x48/apps)
    INSTALL( FILES ${ICON64} DESTINATION ${CMAKE_INSTALL_PREFIX}/share/icons/hicolor/64x64/apps)
    INSTALL( FILES ${ICON128} DESTINATION ${CMAKE_INSTALL_PREFIX}/share/icons/hicolor/128x128/apps)
    INSTALL( FILES ${ICON256} DESTINATION ${CMAKE_INSTALL_PREFIX}/share/icons/hicolor/256x256/apps)
    INSTALL( FILES ${ICON512} DESTINATION ${CMAKE_INSTALL_PREFIX}/share/icons/hicolor/512x512/apps)
    INSTALL( FILES ${ICONsc} DESTINATION ${CMAKE_INSTALL_PREFIX}/share/icons/hicolor/scalable/apps)

    SET(DESKTOP ${QUCS_NAME}.desktop )
    INSTALL( FILES ${DESKTOP} DESTINATION ${CMAKE_INSTALL_PREFIX}/share/applications)
    # The file types the desktop entry names (update-mime-database picks
    # them up; distribution packages run it).
    INSTALL( FILES ${QUCS_NAME}-mime.xml DESTINATION ${CMAKE_INSTALL_PREFIX}/share/mime/packages
             RENAME ${QUCS_NAME}.xml)
endif()




#
# configure Apple bundle information
#
IF(APPLE)
    # set information on Info.plist file
    SET(MACOSX_BUNDLE_INFO_STRING "${PROJECT_NAME} ${PROJECT_VERSION}")
    SET(MACOSX_BUNDLE_BUNDLE_VERSION "${PROJECT_NAME} ${PROJECT_VERSION}")
    SET(MACOSX_BUNDLE_LONG_VERSION_STRING "${PROJECT_NAME} ${PROJECT_VERSION}")
    SET(MACOSX_BUNDLE_SHORT_VERSION_STRING "${PROJECT_VERSION}")
    SET(MACOSX_BUNDLE_COPYRIGHT "${PROJECT_COPYRIGHT_YEAR} ${PROJECT_VENDOR}")
    SET(MACOSX_BUNDLE_GUI_IDENTIFIER "${PROJECT_DOMAIN_SECOND}.${PROJECT_DOMAIN_FIRST}")
    # The name macOS shows: the application menu's title, its About, Hide
    # and Quit, the Dock's. (The executable, the bundle's folder and the
    # application's own name - its caches' and data's folders - stay
    # qucs-s: main() sets it.)
    SET(MACOSX_BUNDLE_BUNDLE_NAME "Physics Room")
    SET(MACOSX_BUNDLE_ICON_FILE qucs.icns)

    # set where in the bundle to put the icns file
    SET_SOURCE_FILES_PROPERTIES(${CMAKE_CURRENT_SOURCE_DIR}/bitmaps/qucs.icns PROPERTIES MACOSX_PACKAGE_LOCATION Resources)
    # include the icns file in the target
    SET(APP_EXTRA_SRCS ${APP_EXTRA_SRCS} ${CMAKE_CURRENT_SOURCE_DIR}/bitmaps/qucs.icns)

    # This tells cmake where to place the translations inside the bundle
    #SET_SOURCE_FILES_PROPERTIES( ${LANG_SRCS} PROPERTIES MACOSX_PACKAGE_LOCATION Resources/lang )
    # include the translation files in the target
    #SET(RESOURCES_SRCS ${RESOURCES_SRCS} ${LANG_SRCS})
ENDIF(APPLE)

set(app_icon_resource_windows "${CMAKE_CURRENT_SOURCE_DIR}/qucs_icon.rc")
#
#  CMake's way of creating an executable
#
#
# Everything except the entry point is compiled once into an object library
# that the application and the unit tests (tests/) link identically.
#
if(QUCS_PDF_VIEWER AND Qt6Pdf_FOUND)
  list(APPEND QUCS_SRCS pdfdoc.cpp pdfvector.cpp plotdigitizer.cpp plotdigitizer_trace.cpp plotdigitizer_raster.cpp plotdigitizerpanel.cpp)
endif()
if(QUCS_GPU_VIEW_ON)
  list(APPEND QUCS_SRCS rhicanvas.cpp multiphysicsviewgpu.cpp layoutviewgpu.cpp view3dgpu.cpp)
endif()
set(QUCS_CORE_SRCS ${QUCS_SRCS})
list(REMOVE_ITEM QUCS_CORE_SRCS main.cpp)
# RF 2.5D's two large dense LUs (rf25/rf25_dense.cpp): on macOS
# Accelerate's LAPACK, its new interface - macOS 13.3's, told at run time,
# the framework weak through fem (multiphysics/CMakeLists) - where the SDK
# has it; Eigen's elsewhere and before.
if(APPLE AND QUCS_ACCELERATE_FRAMEWORK)
  include(CheckCXXSourceCompiles)
  set(CMAKE_REQUIRED_LIBRARIES ${QUCS_ACCELERATE_FRAMEWORK})
  set(CMAKE_REQUIRED_DEFINITIONS -DACCELERATE_NEW_LAPACK)
  check_cxx_source_compiles("
    #include <Accelerate/Accelerate.h>
    int main() { __LAPACK_int n = 1, info = 0, pivot = 0; __LAPACK_double_complex a = 1; zgetrf_(&n, &n, &a, &n, &pivot, &info); return int(info); }" QUCS_ACCELERATE_NEW_LAPACK)
  unset(CMAKE_REQUIRED_DEFINITIONS)
  unset(CMAKE_REQUIRED_LIBRARIES)
  if(QUCS_ACCELERATE_NEW_LAPACK)
    set_property(SOURCE rf25/rf25_dense.cpp APPEND PROPERTY COMPILE_DEFINITIONS QUCS_ACCELERATE_LAPACK)
  endif()
  message(STATUS "RF 2.5D dense LU: Accelerate's LAPACK (its new interface: ${QUCS_ACCELERATE_NEW_LAPACK})")
endif()
# Where Accelerate's is not - Linux, Windows -, OpenBLAS's LAPACK
# (rf25/rf25_openblas.cpp), multithreaded, chosen in RF 2.5D > Settings…
# (Automatic: Accelerate's, else OpenBLAS's, else Eigen's): pkg-config's
# openblas, else libopenblas under OpenBLAS_ROOT or the system's - Debian's
# and Ubuntu's libopenblas-openmp-dev, MSYS2's openblas. Off on macOS by
# default: Accelerate's is there, and exports the same names (a build with
# both says which it found them in: rf25_openblas.cpp's here()).
# QUCS_SPARSE_SOLVERS_REQUIRED (multiphysics/CMakeLists.txt) fails the
# configure where it is asked for and not found, as for MUMPS and STRUMPACK.
if(APPLE)
  set(QUCS_WITH_OPENBLAS_DEFAULT OFF)
else()
  set(QUCS_WITH_OPENBLAS_DEFAULT ON)
endif()
option(QUCS_WITH_OPENBLAS "Factorize RF 2.5D's dense systems by OpenBLAS's LAPACK where it is found" ${QUCS_WITH_OPENBLAS_DEFAULT})
set(QUCS_OPENBLAS_LINK "")
if(QUCS_WITH_OPENBLAS)
  find_package(PkgConfig QUIET)
  if(PKG_CONFIG_FOUND)
    pkg_check_modules(QUCS_OPENBLAS_PC QUIET IMPORTED_TARGET openblas)
  endif()
  if(QUCS_OPENBLAS_PC_FOUND)
    set(QUCS_OPENBLAS_LINK PkgConfig::QUCS_OPENBLAS_PC)
    set(QUCS_OPENBLAS_FROM "pkg-config openblas ${QUCS_OPENBLAS_PC_VERSION}")
  else()
    find_library(OPENBLAS_LIBRARY NAMES openblas HINTS ${OpenBLAS_ROOT} ENV OpenBLAS_ROOT PATH_SUFFIXES lib lib64)
    if(OPENBLAS_LIBRARY)
      set(QUCS_OPENBLAS_LINK ${OPENBLAS_LIBRARY})
      set(QUCS_OPENBLAS_FROM "${OPENBLAS_LIBRARY}")
    endif()
  endif()
endif()
if(QUCS_OPENBLAS_LINK)
  set_property(SOURCE rf25/rf25_openblas.cpp APPEND PROPERTY COMPILE_DEFINITIONS QUCS_OPENBLAS)
  # A sweep's frequencies at once factorize side by side, OpenBLAS on one
  # thread each: called inside an OpenMP region of rf25_openblas.cpp's own,
  # OpenBLAS's OpenMP build keeps to one (rf25/rf25_openblas.h). OpenMP for
  # that file alone - the rest of the core's Eigen kept to one thread - and
  # its runtime, OpenBLAS's: GCC's libgomp on Linux and MSYS2, libomp
  # (OpenMP_ROOT) on macOS. Without it such factorizations are Eigen's.
  # (OpenMP_ROOT heeded: the project's minimum, 3.10, leaves it not.)
  if(POLICY CMP0074)
    cmake_policy(SET CMP0074 NEW)
  endif()
  find_package(OpenMP COMPONENTS CXX QUIET)
  if(OpenMP_CXX_FOUND)
    separate_arguments(QUCS_OPENMP_FLAGS UNIX_COMMAND "${OpenMP_CXX_FLAGS}")
    set_property(SOURCE rf25/rf25_openblas.cpp APPEND PROPERTY COMPILE_OPTIONS ${QUCS_OPENMP_FLAGS})
    if(OpenMP_CXX_INCLUDE_DIRS)
      set_property(SOURCE rf25/rf25_openblas.cpp APPEND PROPERTY INCLUDE_DIRECTORIES ${OpenMP_CXX_INCLUDE_DIRS})
    endif()
    set_property(SOURCE rf25/rf25_openblas.cpp APPEND PROPERTY COMPILE_DEFINITIONS QUCS_OPENBLAS_OPENMP)
    list(APPEND QUCS_OPENBLAS_LINK ${OpenMP_CXX_LIBRARIES})
  endif()
  message(STATUS "RF 2.5D dense LU: OpenBLAS's LAPACK (${QUCS_OPENBLAS_FROM}; side by side through OpenMP: ${OpenMP_CXX_FOUND})")
else()
  message(STATUS "RF 2.5D dense LU: no OpenBLAS (QUCS_WITH_OPENBLAS ${QUCS_WITH_OPENBLAS})")
  if(QUCS_WITH_OPENBLAS AND QUCS_SPARSE_SOLVERS_REQUIRED)
    message(FATAL_ERROR "OpenBLAS not found (pkg-config's openblas, or OpenBLAS_ROOT) and QUCS_SPARSE_SOLVERS_REQUIRED is on")
  endif()
endif()
add_library(qucs-core OBJECT ${QUCS_HDRS} ${QUCS_CORE_SRCS} ${QUCS_MOC_SRCS})
set(QUCS_LINK_LIBRARIES
    components diagrams dialogs geometry paintings extsimkernels spicecomponents magnetics qt3_compat
    fem layoutrouter gdstk
    Qt6::Core  Qt6::Gui  Qt6::Widgets Qt6::Svg  Qt6::SvgWidgets Qt6::Xml  Qt6::PrintSupport )
if(QUCS_PDF_VIEWER AND Qt6Pdf_FOUND)
  list(APPEND QUCS_LINK_LIBRARIES Qt6::Pdf)
endif()
if(QUCS_SCRIPTING AND Qt6Qml_FOUND)
  list(APPEND QUCS_LINK_LIBRARIES Qt6::Qml)
endif()
if(QUCS_GPU_VIEW_ON)
  list(APPEND QUCS_LINK_LIBRARIES Qt6::GuiPrivate)
endif()
if(APPLE)
  # App Nap held off while a run is under way (fullspeed.cpp): the one file
  # of Objective-C++, by its own option so that the rest needs no such
  # language of CMake's.
  set_property(SOURCE fullspeed.cpp APPEND PROPERTY COMPILE_OPTIONS -x objective-c++ -fno-objc-arc)
  list(APPEND QUCS_LINK_LIBRARIES "-framework Foundation")
endif()
if(UNIX AND NOT APPLE)
  # forkpty() for the Terminal and Python Shell docks (processconsole.cpp)
  list(APPEND QUCS_LINK_LIBRARIES util)
endif()
if(QUCS_OPENBLAS_LINK)
  list(APPEND QUCS_LINK_LIBRARIES ${QUCS_OPENBLAS_LINK})
endif()
target_link_libraries(qucs-core PUBLIC ${QUCS_LINK_LIBRARIES})
add_dependencies(qucs-core qucs-commit)
set_target_properties(qucs-core PROPERTIES POSITION_INDEPENDENT_CODE TRUE)

# (The tests' AddressSanitizer options too, empty but on macOS under it: a
# tool's process forked by the sanitized application died in fork() as a
# test's did.)
ADD_EXECUTABLE( ${QUCS_NAME} MACOSX_BUNDLE WIN32
  main.cpp
  tests/sanitizer_options.cpp
  $<TARGET_OBJECTS:qucs-core>
  ${RESOURCES_SRCS}
  ${APP_EXTRA_SRCS}
  ${app_icon_resource_windows}
 )

#
# Tell CMake which libraries we need to link our executable against.
#
TARGET_LINK_LIBRARIES( ${QUCS_NAME} ${QUCS_LINK_LIBRARIES} )
add_dependencies(${QUCS_NAME} qucs-commit)   # (main.cpp)
SET_TARGET_PROPERTIES(${QUCS_NAME} PROPERTIES POSITION_INDEPENDENT_CODE TRUE)
IF(APPLE)
  # CMake's own template plus the document types: the Finder offers the
  # application for schematics, data displays, symbols and netlists.
  SET_TARGET_PROPERTIES(${QUCS_NAME} PROPERTIES
    MACOSX_BUNDLE_INFO_PLIST ${CMAKE_CURRENT_SOURCE_DIR}/MacOSXBundleInfo.plist.in)
ENDIF()

#
# Unit tests (QtTest); run with `ctest --test-dir build --output-on-failure`.
#
option(QUCS_BUILD_TESTS "Build the qucs-s unit tests" ON)
if(QUCS_BUILD_TESTS AND EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/tests/CMakeLists.txt)
  add_subdirectory(tests)
endif()
#
# Prepare the installation
#
SET(plugin_dest_dir bin)
SET(qtconf_dest_dir bin)
SET(APPS "${CMAKE_INSTALL_PREFIX}/bin/${PROJECT_NAME}")
IF(APPLE)
  SET(plugin_dest_dir ${PROJECT_NAME}.app/Contents/MacOS)
  SET(qtconf_dest_dir ${PROJECT_NAME}.app/Contents/Resources)
  SET(APPS "${CMAKE_INSTALL_PREFIX}/bin/${PROJECT_NAME}.app")
ENDIF(APPLE)

IF(WIN32)
  SET(APPS "${CMAKE_INSTALL_PREFIX}/bin/${PROJECT_NAME}.exe")
ENDIF(WIN32)

#
# Install the Qucs application, on Apple, the bundle is
# installed as on other platforms it'll go into the bin directory.
#
INSTALL(TARGETS ${QUCS_NAME}
    BUNDLE DESTINATION bin COMPONENT Runtime
    RUNTIME DESTINATION bin COMPONENT Runtime
    )

#
# Install needed Qt plugins by copying directories from the qt installation
# One can cull what gets copied by using 'REGEX "..." EXCLUDE'
#
IF(APPLE AND QT_PLUGINS_DIR)
  INSTALL(DIRECTORY "${QT_PLUGINS_DIR}/imageformats" DESTINATION bin/${plugin_dest_dir}/plugins COMPONENT Runtime)
ENDIF()
#
# install a qt.conf file
# this inserts some cmake code into the install script to write the file
#
IF(APPLE)
INSTALL(CODE "
    file(WRITE \"\${CMAKE_INSTALL_PREFIX}/bin/${qtconf_dest_dir}/qt.conf\" \"\")
    " COMPONENT Runtime)
ENDIF()

#--------------------------------------------------------------------------------
# Use BundleUtilities to get all other dependencies for the application to work.
# It takes a bundle or executable along with possible plugins and inspects it
# for dependencies.  If they are not system dependencies, they are copied.

# directories to look for dependencies
IF(APPLE)
  SET(DIRS ${QT_LIBRARY_DIRS})
ENDIF()

# Now the work of copying dependencies into the bundle/package
# The quotes are escaped and variables to use at install time have their $ escaped
# An alternative is the do a configure_file() on a script and use install(SCRIPT  ...).
# Note that the image plugins depend on QtSvg and QtXml, and it got those copied
# over.
IF(APPLE)
INSTALL(CODE "
    file(GLOB_RECURSE QTPLUGINS
      \"\${CMAKE_INSTALL_PREFIX}/bin/${plugin_dest_dir}/plugins/*${CMAKE_SHARED_LIBRARY_SUFFIX}\")
    include(BundleUtilities)
    fixup_bundle(\"${APPS}\" \"\${QTPLUGINS}\" \"${DIRS}\")
    " COMPONENT Runtime)
ENDIF()

INSTALL( FILES ${SCRIPTS} DESTINATION bin/ )

INSTALL( FILES ${QUCS_NAME}.1 DESTINATION share/man/man1 )

# Install wrapper scripts
IF(WIN32)
  SET(SCRIPTS qucs_run_hdl.bat qucs_run_verilog.bat qucs_mkdigilib.bat)
ELSE()
  SET(SCRIPTS qucs_run_hdl qucs_run_verilog qucs_mkdigilib)
ENDIF()
INSTALL( FILES ${SCRIPTS} PERMISSIONS OWNER_EXECUTE OWNER_WRITE OWNER_READ
    GROUP_EXECUTE GROUP_READ WORLD_EXECUTE WORLD_READ DESTINATION bin/ )


# To Create a package, one can run "cpack -G DragNDrop CPackConfig.cmake" on Mac OS X
# where CPackConfig.cmake is created by including CPack
# And then there's ways to customize this as well
#set(CPACK_BINARY_DRAGNDROP ON)
#include(CPack)



