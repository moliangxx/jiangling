package com.example.jiangling.data.photo

import android.content.Context
import android.graphics.BitmapFactory
import java.io.File

/**
 * 照片落盘（2026-11-28 新增）。
 *
 * 统一放在 App 私有目录 `filesDir/photos/`：不需要存储权限，卸载即清理；
 * 如需导出到系统相册，另行用 MediaStore 复制，不在本类里做。
 */
object PhotoStore {

    fun dir(context: Context): File =
        File(context.filesDir, "photos").apply { if (!exists()) mkdirs() }

    fun file(context: Context, name: String): File = File(dir(context), name)

    /**
     * 保存一张 JPEG，返回入库用的元数据；不是有效图片（或过小）返回 null。
     *
     * 宽高用 `inJustDecodeBounds` 只读文件头，不整图解码，避免列表页内存抖动。
     */
    fun save(context: Context, bytes: ByteArray): Photo? {
        if (bytes.size < 1024) return null
        val takenAt = System.currentTimeMillis()
        val name = "$takenAt.jpg"
        return runCatching {
            file(context, name).writeBytes(bytes)
            val options = BitmapFactory.Options().apply { inJustDecodeBounds = true }
            BitmapFactory.decodeByteArray(bytes, 0, bytes.size, options)
            Photo(
                takenAt = takenAt,
                width = options.outWidth.coerceAtLeast(0),
                height = options.outHeight.coerceAtLeast(0),
                byteSize = bytes.size,
                fileName = name,
            )
        }.getOrNull()
    }
}
