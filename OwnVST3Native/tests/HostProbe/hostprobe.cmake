# Test plugin only, never shipped. Goes into the SDK's own build, so its smtg_* helpers and flags
# apply the way they do to the samples:
#   cmake -S <vst3sdk> -B build-plugins -DCMAKE_PROJECT_vstsdk_INCLUDE=<this file>
set_property(GLOBAL PROPERTY OWNVST3_HOSTPROBE_DIR "${CMAKE_CURRENT_LIST_DIR}")

function(ownvst3_add_hostprobe)
    get_property(dir GLOBAL PROPERTY OWNVST3_HOSTPROBE_DIR)

    smtg_add_vst3plugin(hostprobe
        ${dir}/HostProbe.cpp
        ${SDK_ROOT}/public.sdk/source/vst/vstsinglecomponenteffect.cpp
    )
    target_compile_features(hostprobe PUBLIC cxx_std_17)
    target_link_libraries(hostprobe PRIVATE sdk)

    # not smtg_target_setup_options: on Windows that one wants a resource/info.rc next to the sources
    if(SMTG_MAC)
        smtg_target_set_bundle(hostprobe
            BUNDLE_IDENTIFIER "com.ownaudio.hostprobe"
            COMPANY_NAME "OwnAudio"
        )
    endif()
endfunction()

cmake_language(DEFER CALL ownvst3_add_hostprobe)
