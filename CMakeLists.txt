cmake_minimum_required(VERSION 3.16)
project(armdeck_install_gui VERSION 0.1.0 LANGUAGES C CXX)

# Independent LVGL + SDL2 build. This project deliberately does not include
# the taiji CMakeLists.txt and installs nothing into the taiji payload.
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_C_STANDARD 11)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

find_package(Threads REQUIRED)
find_package(PkgConfig REQUIRED)
pkg_check_modules(SDL2 REQUIRED sdl2)
# lv_conf.h enables the LVGL libpng decoder.
pkg_check_modules(PNG REQUIRED libpng)

# In the repository the vendored LVGL lives one level up. Source tarballs for
# packaging carry their own copy at armdeck-install-gui/third_party/lvgl.
set(LVGL_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/lvgl")
if(NOT EXISTS "${LVGL_DIR}/src")
  set(LVGL_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/lvgl")
endif()
if(NOT EXISTS "${LVGL_DIR}/src")
  message(FATAL_ERROR "LVGL sources not found (looked next to and above armdeck-install-gui)")
endif()

file(GLOB_RECURSE LVGL_SOURCES CONFIGURE_DEPENDS
  "${LVGL_DIR}/src/*.c"
)
# macOS/Finder duplicate files must never be compiled.
list(FILTER LVGL_SOURCES EXCLUDE REGEX "[ ]2\\.c$")

add_library(install_gui_lvgl STATIC ${LVGL_SOURCES})
target_include_directories(install_gui_lvgl PUBLIC
  "${LVGL_DIR}"
  "${LVGL_DIR}/include"
  ${PNG_INCLUDE_DIRS}
)
target_link_libraries(install_gui_lvgl PUBLIC ${PNG_LIBRARIES} m)
target_compile_definitions(install_gui_lvgl PUBLIC
  LV_CONF_PATH="${CMAKE_CURRENT_SOURCE_DIR}/lv_conf.h"
)
target_compile_options(install_gui_lvgl PRIVATE -w)

set(GUI_FONT "")
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/assets/fonts/TaijiCJK.ttf")
  set(GUI_FONT "${CMAKE_CURRENT_SOURCE_DIR}/assets/fonts/TaijiCJK.ttf")
elseif(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../assets/fonts/TaijiCJK.ttf")
  set(GUI_FONT "${CMAKE_CURRENT_SOURCE_DIR}/../assets/fonts/TaijiCJK.ttf")
endif()

add_executable(armdeck-install-gui
  src/main.cpp
  src/installer_cli.cpp
  src/wizard.cpp
)
target_include_directories(armdeck-install-gui PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/src"
  ${SDL2_INCLUDE_DIRS}
  ${PNG_INCLUDE_DIRS}
)
target_link_directories(armdeck-install-gui PRIVATE ${SDL2_LIBRARY_DIRS})
target_link_libraries(armdeck-install-gui PRIVATE
  install_gui_lvgl ${SDL2_LIBRARIES} ${PNG_LIBRARIES} Threads::Threads
)
target_compile_definitions(armdeck-install-gui PRIVATE
  ARMDECK_INSTALL_BIN="/usr/local/bin/armdeck-install"
  ARMDECK_INSTALL_GUI_VERSION="${PROJECT_VERSION}"
  TAIJI_INSTALL_GUI_BUILD_FONT="${GUI_FONT}"
)
target_compile_options(armdeck-install-gui PRIVATE
  -Wall -Wextra -Wno-unused-parameter -Wno-sign-compare
)

install(TARGETS armdeck-install-gui RUNTIME DESTINATION bin)
install(FILES packaging/desktop/armdeck-install-gui.desktop
        DESTINATION share/applications)
if(GUI_FONT)
  install(FILES "${GUI_FONT}"
          DESTINATION share/armdeck-install-gui RENAME TaijiCJK.ttf)
  set(GUI_FONT_LICENSE "${CMAKE_CURRENT_SOURCE_DIR}/assets/fonts/OFL.txt")
  if(EXISTS "${GUI_FONT_LICENSE}")
    install(FILES "${GUI_FONT_LICENSE}"
            DESTINATION share/licenses/armdeck-install-gui)
  endif()
endif()
