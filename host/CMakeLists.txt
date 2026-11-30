# PCSX2's host for PeOS (docs/pcsx2-port-plan.md, phase 4): Big Picture in
# a Starlight window. build.sh copies this folder into PCSX2's tree as
# pcsx2-peos/ (patches/0007 adds it to the top CMakeLists.txt).
add_executable(pcsx2-peos)

target_sources(pcsx2-peos PRIVATE
	Main.cpp
	PeOSKeys.cpp
)

target_include_directories(pcsx2-peos PRIVATE
	"${CMAKE_BINARY_DIR}/common/include"
	"${CMAKE_SOURCE_DIR}/pcsx2"
)

# OpenGL: Mesa (peos_gl, -lGL-peos), pulled in whole by peos_gl_create
# (the core's GLContextPeOS refers to it weakly).
target_link_libraries(pcsx2-peos PRIVATE
	PCSX2_FLAGS
	PCSX2
	-Wl,-u,peos_gl_create
	GL-peos
	drm
	z
)
