# -----------------------------------------------------------------------------
# Creates and writes the build string after building a client or server product
# -----------------------------------------------------------------------------
# S21 client / S3 server use the same shape the release builder stamps on shipped
# builds:
#   R5pc_r5-211_J12_CL6933961_<YYYY-MM-DD>_<NNN>_R5F
# Local builds carry sequence 000; the release builder writes the real one.
#
# client_s30 deliberately does not write build.txt: its identity is the PE
# version (resource/sdk_version.rc) plus the S30 image TimeDateStamp checked in
# s30_image.h, not a build string.
function( WriteBuildString PRODUCT OUTPUT_DIR )
    if( NOT PRODUCT STREQUAL "client" AND NOT PRODUCT STREQUAL "server" )
        message( FATAL_ERROR "PostBuild: unsupported PRODUCT '${PRODUCT}' (expected client or server)" )
    endif()

    string( TIMESTAMP CURRENT_DATE "%Y-%m-%d" )

    set( BUILD_STRING
        "R5pc_r5-211_J12_CL6933961_${CURRENT_DATE}_000_R5F\n"
    )

    file( WRITE
        "${CMAKE_SOURCE_DIR}/${OUTPUT_DIR}/build.txt" "${BUILD_STRING}"
    )
endfunction()

# Initiate the creation command
if( NOT DEFINED PRODUCT )
    message( FATAL_ERROR "PostBuild: PRODUCT is not set (pass -DPRODUCT=<client|server>)" )
endif()
WriteBuildString( "${PRODUCT}" "../../../game" )
