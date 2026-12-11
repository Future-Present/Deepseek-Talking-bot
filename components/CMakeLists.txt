# 定义变量：源文件路径（相对当前 CMakeLists.txt）
set(src_dirs LED audio UART WIFI internet files)

# 定义变量：头文件路径（相对当前 CMakeLists.txt）
set(inc_dirs LED audio UART WIFI internet files)

# 定义变量：依赖哪些官方文件
# 在 5.0 版本及以下，填 driver 可以包括所有官方文件。在 6.0 版本及以上，需填写具体的官方文件夹，如 esp_driver_gpio
set(requires driver esp_wifi nvs_flash esp_http_client mbedtls json esp_timer fatfs)
set(priv_requires espressif__esp-dsp)

idf_component_register(SRC_DIRS ${src_dirs} INCLUDE_DIRS ${inc_dirs} REQUIRES ${requires} PRIV_REQUIRES ${priv_requires})

component_compile_options(-O3)