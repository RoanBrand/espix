set(srcs "")
if(CONFIG_ESPIX_NFSD)
    set(srcs "nfsd.c" "nfs3.c" "rpc.c")
endif()

idf_component_register(
    SRCS
        ${srcs}
    INCLUDE_DIRS
        "include"
    PRIV_INCLUDE_DIRS
        "."
    PRIV_REQUIRES
        espix_fs
        espix_kernel
        espix_proc
        lwip
)
