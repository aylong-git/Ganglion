# Build a clean runtime folder:
#   Ganglion_SSVEP(.exe)
#   lib/      runtime libraries
#   assets/   fonts, images, sounds
#
# Windows finds lib/ through SetDllDirectory in the app. macOS finds lib/
# through @executable_path/lib. BrainFlow loads GanglionLib from the same
# folder as BoardController, so every BrainFlow library stays together.

if(NOT EXE OR NOT OUT_DIR OR NOT ASSET_SRC OR NOT BRAINFLOW_LIB)
    message(FATAL_ERROR "package_runtime.cmake requires EXE, OUT_DIR, ASSET_SRC, and BRAINFLOW_LIB")
endif()

if(NOT EXISTS "${EXE}")
    message(FATAL_ERROR "Executable not found: ${EXE}")
endif()

if(EXISTS "${OUT_DIR}")
    file(REMOVE_RECURSE "${OUT_DIR}")
endif()
file(MAKE_DIRECTORY "${OUT_DIR}/lib")
file(MAKE_DIRECTORY "${OUT_DIR}/assets")

get_filename_component(_exe_name "${EXE}" NAME)
get_filename_component(_exe_dir "${EXE}" DIRECTORY)
file(COPY "${EXE}" DESTINATION "${OUT_DIR}")
file(COPY "${ASSET_SRC}/" DESTINATION "${OUT_DIR}/assets")

function(copy_into_lib _src)
    if(EXISTS "${_src}")
        file(COPY "${_src}" DESTINATION "${OUT_DIR}/lib")
    endif()
endfunction()

if(WIN32)
    foreach(_name BoardController.dll DataHandler.dll GanglionLib.dll)
        if(EXISTS "${BRAINFLOW_LIB}/${_name}")
            copy_into_lib("${BRAINFLOW_LIB}/${_name}")
        elseif(EXISTS "${_exe_dir}/${_name}")
            copy_into_lib("${_exe_dir}/${_name}")
        else()
            message(FATAL_ERROR "Missing runtime library: ${_name}")
        endif()
    endforeach()

    if(EXISTS "${_exe_dir}/glfw3.dll")
        copy_into_lib("${_exe_dir}/glfw3.dll")
    elseif(EXISTS "${_exe_dir}/lib/glfw3.dll")
        copy_into_lib("${_exe_dir}/lib/glfw3.dll")
    else()
        message(FATAL_ERROR "Missing runtime library: glfw3.dll")
    endif()

    # glfw3.dll from vcpkg uses the dynamic VC runtime. Copy it beside the
    # other libraries when the redistributable files are available.
    set(_crt_names vcruntime140.dll vcruntime140_1.dll msvcp140.dll)
    foreach(_crt IN LISTS _crt_names)
        if(EXISTS "${_exe_dir}/${_crt}")
            copy_into_lib("${_exe_dir}/${_crt}")
        endif()
    endforeach()
    if(NOT EXISTS "${OUT_DIR}/lib/vcruntime140.dll")
        set(_crt_globs)
        if(DEFINED ENV{VCToolsRedistDir})
            file(GLOB _crt_globs
                "$ENV{VCToolsRedistDir}/x64/Microsoft.VC*.CRT/vcruntime140.dll"
                "$ENV{VCToolsRedistDir}/x64/Microsoft.VC*.CRT/vcruntime140_1.dll"
                "$ENV{VCToolsRedistDir}/x64/Microsoft.VC*.CRT/msvcp140.dll")
        endif()
        if(NOT _crt_globs)
            file(GLOB _crt_globs
                "C:/Program Files/Microsoft Visual Studio/*/*/VC/Redist/MSVC/*/x64/Microsoft.VC*.CRT/vcruntime140.dll"
                "C:/Program Files/Microsoft Visual Studio/*/*/VC/Redist/MSVC/*/x64/Microsoft.VC*.CRT/vcruntime140_1.dll"
                "C:/Program Files/Microsoft Visual Studio/*/*/VC/Redist/MSVC/*/x64/Microsoft.VC*.CRT/msvcp140.dll"
                "C:/Program Files (x86)/Microsoft Visual Studio/*/*/VC/Redist/MSVC/*/x64/Microsoft.VC*.CRT/vcruntime140.dll"
                "C:/Program Files (x86)/Microsoft Visual Studio/*/*/VC/Redist/MSVC/*/x64/Microsoft.VC*.CRT/vcruntime140_1.dll"
                "C:/Program Files (x86)/Microsoft Visual Studio/*/*/VC/Redist/MSVC/*/x64/Microsoft.VC*.CRT/msvcp140.dll")
        endif()
        foreach(_crt_src IN LISTS _crt_globs)
            copy_into_lib("${_crt_src}")
        endforeach()
    endif()
elseif(APPLE)
    set(_copied_dylib FALSE)
    file(GLOB _built_dylibs "${_exe_dir}/*.dylib")
    foreach(_dylib IN LISTS _built_dylibs)
        copy_into_lib("${_dylib}")
        set(_copied_dylib TRUE)
    endforeach()

    foreach(_name
            libBoardController.dylib
            libDataHandler.dylib
            libGanglionLib.dylib
            libBrainFlowBluetooth.dylib
            libsimpleble-c.dylib)
        if(EXISTS "${BRAINFLOW_LIB}/${_name}")
            copy_into_lib("${BRAINFLOW_LIB}/${_name}")
            set(_copied_dylib TRUE)
        endif()
    endforeach()

    if(NOT _copied_dylib)
        message(FATAL_ERROR "No macOS runtime libraries were found to package")
    endif()
else()
    message(FATAL_ERROR "Packaging is supported on Windows and macOS")
endif()

message(STATUS "Packaged ${_exe_name} into ${OUT_DIR}")
