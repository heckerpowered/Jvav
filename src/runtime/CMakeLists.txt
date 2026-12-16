add_library(mamba_runtime STATIC src/string.c)
target_compile_features(mamba_runtime PRIVATE c_std_11)
