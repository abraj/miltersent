cmake_minimum_required(VERSION 3.5)

project(MilterSent C)

option(WITH_SYSTEMD "Install Systemd unit files" ON)
set(SYSTEMD_UNITDIR "${CMAKE_INSTALL_PREFIX}/lib/systemd/system" CACHE PATH "Systemd unit directory")

list(APPEND CMAKE_MODULE_PATH "${PROJECT_SOURCE_DIR}/cmake")

find_package(Threads REQUIRED)
find_package(Milter REQUIRED)

add_executable(miltersent src/miltersent.c)
target_include_directories(miltersent PRIVATE ${Milter_INCLUDE_DIRS})
target_link_libraries(miltersent ${Milter_LIBRARY} ${CMAKE_THREAD_LIBS_INIT})

install(TARGETS miltersent DESTINATION bin)
if(NOT WIN32 AND WITH_SYSTEMD)
	configure_file(systemd/miltersent.service.in ${CMAKE_CURRENT_BINARY_DIR}/systemd/miltersent.service)
	install(FILES ${CMAKE_CURRENT_BINARY_DIR}/systemd/miltersent.service DESTINATION ${SYSTEMD_UNITDIR})
endif()
