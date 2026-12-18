# target_extras.cmake -- what the Android build adds to the frozen CMakeLists.
#
# port/android/jni/CMakeLists.txt is part of the frozen port surface and is
# never edited.  build_apk.py copies it into port/apk/build/jni_src (together
# with platform_android.c, render_gles.c and the sources from this directory),
# re-anchors the two broken path variables (see the note in build_apk.py) and
# appends this file verbatim, so the additions below land on the same
# enclave_core / enclave_port targets the Windows harness builds.
#
# Do not `set(...)` the frozen variables here: this runs after the targets exist.

# port_fixups.h declares ANativeWindow_fromSurface() (which render_gles.c calls
# without its header) and gles_shutdown() (which gles_init() calls before its
# definition).  Force-included for enclave_port only -- the generated
# translation units in enclave_core must not see jni.h.
target_compile_options(enclave_port PRIVATE
                       -include "${CMAKE_CURRENT_LIST_DIR}/port_fixups.h")

# The Android input adapter: lock-free ring, Android -> DirectInput scancode
# table, and the JNI entry points for EnclaveInput plus
# EnclaveNative.setPaused.
target_sources(enclave_port PRIVATE
               "${CMAKE_CURRENT_LIST_DIR}/input_android.c")
target_include_directories(enclave_port PRIVATE
                           "${CMAKE_CURRENT_LIST_DIR}")

# ---------------------------------------------------------------------------
# Optional port layers that the Windows harness also links:
#   port/gles   -- the OpenGL 1.x -> GLES 3.0 compatibility layer (84 opengl32
#                  entry points, 29 gdi32, glu32, the ARB vertex-program
#                  interpreter and the fixed-function shader pair)
#   port/audio  -- Vorbis decoding of the .xwc banks, the mixer and the AAudio
#                  output backend, plus winmm and the DirectSound stubs
#   port/com    -- guest COM objects for DirectInput / DirectSound / Direct3D8
#
# The device build compiles *all* of these, including the file that needs real
# EGL/GLES/AAudio headers (the host harness skips it).
set(ENCLAVE_PORT_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../../..")

foreach(layer_dir
        "${ENCLAVE_PORT_ROOT}/gles/src"
        "${ENCLAVE_PORT_ROOT}/gles/include"
        "${ENCLAVE_PORT_ROOT}/audio/src"
        "${ENCLAVE_PORT_ROOT}/audio/include"
        "${ENCLAVE_PORT_ROOT}/audio/src/third_party"
        "${ENCLAVE_PORT_ROOT}/com/src"
        "${ENCLAVE_PORT_ROOT}/com/include")
  if(IS_DIRECTORY "${layer_dir}")
    target_include_directories(enclave_core PRIVATE "${layer_dir}")
  endif()
endforeach()

file(GLOB ENCLAVE_GLES_SRC   "${ENCLAVE_PORT_ROOT}/gles/src/*.c")
file(GLOB ENCLAVE_AUDIO_SRC  "${ENCLAVE_PORT_ROOT}/audio/src/*.c")
file(GLOB ENCLAVE_AUDIO_TP   "${ENCLAVE_PORT_ROOT}/audio/src/third_party/*.c")
file(GLOB ENCLAVE_COM_SRC    "${ENCLAVE_PORT_ROOT}/com/src/*.c")

# the audio layer's own DirectSound file is not built: port/com owns the guest
# COM objects (IDirectSound8 / IDirectSoundBuffer8) that the engine walks
list(FILTER ENCLAVE_AUDIO_SRC EXCLUDE REGEX "win_dsound\\.c$")

target_sources(enclave_core PRIVATE
               ${ENCLAVE_GLES_SRC}
               ${ENCLAVE_AUDIO_SRC}
               ${ENCLAVE_AUDIO_TP}
               ${ENCLAVE_COM_SRC})

# the import thunk file and the auto-generated fallbacks live here too
target_include_directories(enclave_core PRIVATE "${ENCLAVE_PORT_ROOT}/srec/out_gen")

# port/extthunk: run-time guest thunks (wglGetProcAddress) and the GL extension
# bridge that publishes them.  The bridge header is included by the platform and
# render layers, which are compiled into enclave_port, so both targets see it.
target_include_directories(enclave_core PRIVATE
                           "${ENCLAVE_PORT_ROOT}/extthunk/include")
target_include_directories(enclave_port PRIVATE
                           "${ENCLAVE_PORT_ROOT}/extthunk/include"
                           "${ENCLAVE_PORT_ROOT}/gles/include"
                           "${ENCLAVE_PORT_ROOT}/win32/include")
file(GLOB ENCLAVE_EXTTHUNK_SRC "${ENCLAVE_PORT_ROOT}/extthunk/src/*.c")
target_sources(enclave_core PRIVATE ${ENCLAVE_EXTTHUNK_SRC})

# the dispatcher calls a COM-trampoline hook that the audio/COM layers may
# provide; runtime/com_hook.c supplies weak fallbacks so the link is complete
target_sources(enclave_core PRIVATE
               "${ENCLAVE_PORT_ROOT}/srec/runtime/com_hook.c")

# GLES/EGL/AAudio need the platform libraries on the shared target
target_link_libraries(enclave_port GLESv3 EGL android log aaudio OpenSLES)

# ---------------------------------------------------------------------------
# port/seh -- guest structured exception handling (fs:[0] chain walker, RtlUnwind,
# the MSVC C++ throw contract).  It supplies RaiseException and friends, which the
# Win32 shim no longer defines.
file(GLOB ENCLAVE_SEH_SRC "${ENCLAVE_PORT_ROOT}/seh/src/*.c")
target_include_directories(enclave_core PRIVATE
                           "${ENCLAVE_PORT_ROOT}/seh/include")
target_sources(enclave_core PRIVATE ${ENCLAVE_SEH_SRC})

# ---------------------------------------------------------------------------
# Graphics smoke test: draws a shader + texture scene on the same EGL surface the
# game uses, so a device screenshot proves the GLES 3.0 path on real hardware.
target_sources(enclave_port PRIVATE
               "${CMAKE_CURRENT_LIST_DIR}/gl_demo.c")
target_link_libraries(enclave_port GLESv3 EGL android log m)

# port/gles also ships a Direct3DCreate8 placeholder; the COM layer owns the real
# one, so rename the GL copy for this target only (mirrors the host build's -D).
foreach(gl_src ${ENCLAVE_GLES_SRC})
  get_filename_component(gl_name "${gl_src}" NAME)
  if(gl_name STREQUAL "win_opengl32.c")
    set_source_files_properties("${gl_src}" PROPERTIES
                                COMPILE_DEFINITIONS "win_d3d8_Direct3DCreate8=gl_d3d8_placeholder")
  endif()
endforeach()

# ---------------------------------------------------------------------------
# port/video: our Bink shim (copied verbatim from
# port/video/port_hunks/target_extras.append.cmake -- keep the two in sync).
#
# Without it, the engine's 15 binkw32 imports bind to the *recompiled original*
# decoder.  On the phone that decoder reads the 44-byte Bink 1 header of
# Sbz1/Videos/Gui_Logo_01.bik and then returns 0, so
# CTextureContainer_Video_Bink::OpenVideo throws the CErr built at
# MTextureContainerBink.cpp:699 ("BinkOpen failed on %s"), the GUI create path
# fails and the app's main returns (the phone stops rendering).
#
# bkv_stub.c parses the real .bik header itself (width/height/frames/fps) and
# returns a deterministic placeholder image of that size, so the container gets
# a valid HBINK, creates its pow2 destination (1024x512 for 640x480) and
# BuildInto/BinkCopyToBuffer run every frame.  The full decoder
# (src/bink_player.c + stb_impl.c) needs .bkv sidecars and is NOT linked here;
# bkv_stub.c provides the same bkv_* symbols.
set(ENCLAVE_VIDEO_DIR "${ENCLAVE_PORT_ROOT}/video")
# Full decoder: bink_player.c reads the offline-transcoded .bkv sidecars (MJPEG frames +
# PCM audio) with stb_image, and win_bink.c presents them through the engine's binkw32
# imports.  bkv_stub.c stays available for the freestanding Windows harness, which cannot
# link bink_player.c (POSIX headers); on Android the real player is what we want, so the
# .bkv files must exist next to the .bik files in the game data.
target_sources(enclave_core PRIVATE
               "${ENCLAVE_VIDEO_DIR}/src/bink_player.c"
               "${ENCLAVE_VIDEO_DIR}/src/stb_impl.c"
               "${ENCLAVE_VIDEO_DIR}/src/win_bink.c")
target_include_directories(enclave_core PRIVATE
                           "${ENCLAVE_VIDEO_DIR}/include"
                           "${ENCLAVE_VIDEO_DIR}/third_party")

# The loader references the shim through a *weak* declaration
# (`extern int win_binkw32_override_import(...) __attribute__((weak))` in
# port/srec/runtime/loader.c).  A weak undefined reference does not make the
# linker extract the defining member out of a static archive, so without the
# line below bkv_stub.c/win_bink.c are compiled but never linked in -- the APK
# then silently keeps binding binkw32 imports to the recompiled decoder.  The
# host harness is unaffected because build_fast.py passes every .obj to the
# linker directly.  Force the archive member to be pulled in.
target_link_options(enclave_port PRIVATE
                    "-Wl,--undefined=win_binkw32_override_import")

# ---------------------------------------------------------------------------
# port/video JNI presentation: org.enclave.port.EnclaveVideo (the splash phase
# in MainActivity).  bink_android.c is compiled into enclave_port, not
# enclave_core, because it needs jni.h plus the EGL/GLES/AAudio system libraries
# and it calls the gles_* entry points render_gles.c defines there.  The decoder
# it drives (bink_player.c + stb_impl.c) is already in enclave_core above, so the
# linker pulls those objects in through the JNI wrapper's references.
target_sources(enclave_port PRIVATE
               "${ENCLAVE_VIDEO_DIR}/src/bink_android.c")
target_include_directories(enclave_port PRIVATE
                           "${ENCLAVE_VIDEO_DIR}/include"
                           "${ENCLAVE_VIDEO_DIR}/third_party")

