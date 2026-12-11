#include <stdio.h>
#include "esp_log.h"
#include "esp_err.h"

#include "esp_vfs_fat.h"

#include "files.h"

// 挂载点，所有文件路径都以这个字符串开头
#define MOUNT_POINT     "/storage"
// 分区表里文件系统分区的名字，必须与 partitions.csv 中的写法完全一致
#define PARTITION_LABEL "storage"

// 磨损均衡层的句柄，挂载成功时由函数填写，卸载时要用到
static wl_handle_t s_wl_handle = WL_INVALID_HANDLE;

esp_err_t files_init()
{
    // 挂载配置的结构体，只给需要的成员赋值
    const esp_vfs_fat_mount_config_t mount_config = {
        // 第一次挂载失败时自动格式化；产品固件建议改成 false，防止误清空数据
        .format_if_mount_failed = true,
        // 同时允许打开的最大文件数量，每个打开的文件会占用一个 4 KB 缓冲区
        .max_files = 5,
        // 一个簇的大小（字节），须为2的整数次幂，并且在“扇区大小”和“128 倍扇区大小”之间。0 表示取扇区大小，即每簇 4096 字节
        .allocation_unit_size = 0,
        // 是否只使用一份 FAT 表，false 表示使用两份，可靠性更高
        .use_one_fat = false,
    };

    // 本函数将完成：按名字找分区、挂载 WL、挂载 FAT、把挂载点注册到 VFS
    esp_err_t err = esp_vfs_fat_spiflash_mount_rw_wl(MOUNT_POINT, PARTITION_LABEL, &mount_config, &s_wl_handle);
    /* 挂载失败时打印错误码；分区名写错或分区表没烧写都会走到这里 */
    if (err != ESP_OK) {
        ESP_LOGE("files", "mount failed: %s", esp_err_to_name(err));
        return err;
    }

    /* 挂载成功后打印容量，确认文件系统可用 */
    files_print_space();

    return ESP_OK;
}

esp_err_t files_print_space()
{
    // 存储文件系统的总字节数
    uint64_t total_bytes = 0;
    // 存储文件系统的剩余字节数
    uint64_t free_bytes = 0;
    // 查询挂载点的容量信息，内部使用 FatFs 的 API f_getfree
    esp_err_t err = esp_vfs_fat_info(MOUNT_POINT, &total_bytes, &free_bytes);
    // 查询失败通常说明挂载点没有注册成功
    if (err != ESP_OK) {
        ESP_LOGE("files", "info failed: %s", esp_err_to_name(err));
        return err;
    }
    else
    {
        ESP_LOGI("files", "total=%.2fKB, free=%.2fKB, used=%.2fKB", (float)total_bytes / 1024.0f, (float)free_bytes / 1024.0f, (float)(total_bytes - free_bytes));
    }

    return ESP_OK;
}
