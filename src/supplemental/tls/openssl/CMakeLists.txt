include(FindThreads)

if (NNG_TLS_ENGINE STREQUAL "open")
    set(NNG_TLS_OPENSSL ON)
    nng_sources(openssl.c)

    if (NNG_TLS_OPENSSL_HAVE_GM_NW)
        # The bundled vendor libraries have distinct ARM64 and x86-64 builds.
        set(NNG_TLS_NW_ROOT "${PROJECT_SOURCE_DIR}/extern/nw" CACHE PATH
            "Nanwang TLS SDK root")
        if (CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$")
            set(_nw_libdir "${NNG_TLS_NW_ROOT}/libx86")
        else ()
            set(_nw_libdir "${NNG_TLS_NW_ROOT}/lib")
        endif ()
        set(NNG_TLS_NW_LIBRARY_DIR "${_nw_libdir}" CACHE PATH
            "Nanwang TLS library directory for the target architecture")
        nng_include_directories("${NNG_TLS_NW_ROOT}/include")
        # The vendor proxy's RUNPATH points at its original build machine.
        # Keep its dependencies directly reachable via our own RUNPATH.
        nng_link_libraries_public(
            "-Wl,--push-state,--no-as-needed"
            "${NNG_TLS_NW_LIBRARY_DIR}/libcn_x509_common.so"
            "${NNG_TLS_NW_LIBRARY_DIR}/libcn_x509_crypto.so"
            "-Wl,--pop-state")
        foreach (_lib cn_x509_engine cn_x509_proxy ssl crypto)
            nng_link_libraries_public("${NNG_TLS_NW_LIBRARY_DIR}/lib${_lib}.so")
        endforeach ()
        nng_defines(NNG_TLS_OPENSSL_HAVE_GM_NW)
    elseif (TARGET openssl)
        # Honor an OpenSSL or TASSL target supplied by the parent project.
        nng_link_libraries(openssl)
    else ()
        # OPENSSL_ROOT_DIR can point to TASSL when GM support is requested.
        if (NOT DEFINED CMAKE_FIND_PACKAGE_PREFER_CONFIG)
            set(CMAKE_FIND_PACKAGE_PREFER_CONFIG TRUE)
            nng_find_package(OpenSSL)
            unset(CMAKE_FIND_PACKAGE_PREFER_CONFIG)
        else ()
            nng_find_package(OpenSSL)
        endif ()
        nng_link_libraries_public(OpenSSL::SSL OpenSSL::Crypto)
    endif ()

    if (NNG_TLS_OPENSSL_HAVE_GM)
        nng_defines(NNG_TLS_OPENSSL_HAVE_GM)
    endif ()
    nng_defines(NNG_TLS_ENGINE_INIT=nng_tls_engine_init_open)
    nng_defines(NNG_TLS_ENGINE_FINI=nng_tls_engine_fini_open)
    nng_defines(NNG_SUPP_TLS)
    nng_defines(NNG_TLS_ENGINE_OPENSSL)
endif ()
