# Copy only the files a local run needs next to the built binary.
# Development builds keep libraries beside the executable so build.bat and
# build.sh can launch the app without an extra packaging step.

if(NOT EXE_DIR OR NOT ASSET_SRC OR NOT BRAINFLOW_LIB)
    message(FATAL_ERROR "copy_runtime_deps.cmake requires EXE_DIR, ASSET_SRC, and BRAINFLOW_LIB")
endif()

file(MAKE_DIRECTORY "${EXE_DIR}/assets")
file(COPY "${ASSET_SRC}/" DESTINATION "${EXE_DIR}/assets")

if(WIN32)
    set(_runtime
        BoardController.dll
        DataHandler.dll
        GanglionLib.dll
    )
    # Previous builds copied the whole BrainFlow lib folder, including import
    # libraries and boards this app never opens.
    set(_junk
        BoardController.lib
        BrainBitLib.dll
        BrainBitLib.lib
        Brainflow.dll
        Brainflow.lib
        BrainFlowBluetooth.dll
        BrainFlowBluetooth.lib
        DataHandler.lib
        DSPFilters.lib
        eego-SDK.dll
        GanglionLib.lib
        gforce64.dll
        gForceSDKWrapper.dll
        kissfft-double.lib
        MLModule.dll
        MLModule.lib
        MuseLib.dll
        MuseLib.lib
        neurosdk-x64.dll
        neurosdk-x86.dll
        onnxruntime_x64.dll
        onnxruntime_x86.dll
        sensor.dll
        simpleble-c.dll
        SynchroniLib.dll
        SynchroniLib.lib
        Unicorn.dll
        WaveLib.lib
    )
elseif(APPLE)
    set(_runtime
        libBoardController.dylib
        libDataHandler.dylib
        libGanglionLib.dylib
        libBrainFlowBluetooth.dylib
        libsimpleble-c.dylib
    )
    set(_junk
        libBrainflow.a
        libDSPFilters.a
        libWaveLib.a
        libkissfft-double.a
    )
else()
    set(_runtime)
    set(_junk)
endif()

foreach(_name IN LISTS _runtime)
    set(_src "${BRAINFLOW_LIB}/${_name}")
    if(EXISTS "${_src}")
        file(COPY "${_src}" DESTINATION "${EXE_DIR}")
    endif()
endforeach()

foreach(_name IN LISTS _junk)
    if(EXISTS "${EXE_DIR}/${_name}")
        file(REMOVE "${EXE_DIR}/${_name}")
    endif()
endforeach()
