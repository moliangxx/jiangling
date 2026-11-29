package com.example.jiangling.data.photo

import androidx.room.Dao
import androidx.room.Delete
import androidx.room.Entity
import androidx.room.Insert
import androidx.room.PrimaryKey
import androidx.room.Query
import kotlinx.coroutines.flow.Flow

/**
 * 相册照片（2026-11-28 新增）。
 *
 * 图片本体存 `filesDir/photos/<fileName>`，数据库只放元数据：
 * 照片是 MB 级二进制，塞进 BLOB 会让日志/命令查询也跟着变慢。
 */
@Entity(tableName = "photo")
data class Photo(
    @PrimaryKey(autoGenerate = true) val id: Long = 0,
    /** 拍摄/入库时间（毫秒），列表按它倒序 */
    val takenAt: Long,
    val width: Int,
    val height: Int,
    /** 原始字节数，用于列表上显示大小 */
    val byteSize: Int,
    /** 相对文件名（不含目录），实际路径由 PhotoStore.file() 拼 */
    val fileName: String,
)

@Dao
interface PhotoDao {

    @Insert
    suspend fun insert(photo: Photo): Long

    /** 相册列表：新拍的在最上面 */
    @Query("SELECT * FROM photo ORDER BY takenAt DESC")
    fun observeAll(): Flow<List<Photo>>

    @Delete
    suspend fun delete(photo: Photo)
}
