package com.example.jiangling.data.log

import android.content.Context
import android.content.Intent
import androidx.core.content.FileProvider
import org.json.JSONArray
import org.json.JSONObject
import java.io.File
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale

/**
 * 日志导出：把当前查询到的日志写成文件，并通过系统分享发出。
 *
 * 设计要点：
 * - **UTF-8 写文件**：日志内容含中文，必须与固件/解析端一致（两端都用 UTF-8）；
 * - **保留原始毫秒时间戳**：每行的 time 是手机收到日志的时刻（Long），
 *   排查延迟/时序问题时比可读时间更有用；
 * - **导出全量**（不做等级筛选）：传进来的 List 就是当前查询范围的全部日志，
 *   页面上的等级筛选只影响显示，不裁掉导出内容；
 * - **系统分享而非直接写公共目录**：targetSdk 36 下无需存储权限，
 *   用 FileProvider 把 cache 里的文件以 content:// 授权给微信/邮件/网盘。
 *
 * authority 与 AndroidManifest.xml 的 provider、res/xml/file_paths.xml 对应。
 */
object LogExporter {

    enum class Format(val extension: String, val mime: String) {
        TXT("txt", "text/plain"),
        JSON("json", "application/json")
    }

    /** 导出结果：成功返回文件 info，失败返回错误文字（UI 用 Toast 显示） */
    sealed interface Result {
        data class Ok(val fileName: String, val count: Int) : Result
        data class Fail(val message: String) : Result
    }

    private val fullTimeFmt = SimpleDateFormat("yyyy-MM-dd HH:mm:ss.SSS", Locale.getDefault())
    private val fileStampFmt = SimpleDateFormat("yyyyMMdd_HHmmss", Locale.getDefault())

    /**
     * 生成文件并拉起系统分享。
     * 必须在主线程调用（会 startActivity）。
     */
    fun export(context: Context, logs: List<Log>, format: Format): Result = runCatching<Result> {
        val stamp = fileStampFmt.format(Date())
        val fileName = "jiangling_logs_$stamp.${format.extension}"

        val dir = File(context.cacheDir, "export").apply { if (!exists()) mkdirs() }
        val file = File(dir, fileName)
        val text = when (format) {
            Format.TXT -> buildTxt(logs)
            Format.JSON -> buildJson(logs)
        }
        file.writeText(text, Charsets.UTF_8)

        val uri = FileProvider.getUriForFile(
            context,
            "${context.packageName}.fileprovider",
            file
        )
        val sendIntent = Intent(Intent.ACTION_SEND).apply {
            type = format.mime
            putExtra(Intent.EXTRA_STREAM, uri)
            putExtra(Intent.EXTRA_SUBJECT, "江灵日志 $fileName")
            addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION)
        }
        context.startActivity(Intent.createChooser(sendIntent, "导出日志"))
        Result.Ok(fileName, logs.size)
    }.getOrElse { Result.Fail(it.message ?: "导出失败") }

    /** 纯文本：一行一条，字段用竖线分隔，肉眼可读、Excel 也能按 | 分列 */
    private fun buildTxt(logs: List<Log>): String = buildString {
        appendLine("江灵日志导出")
        appendLine("导出时间: ${fullTimeFmt.format(Date())}")
        appendLine("日志条数: ${logs.size}")
        if (logs.isNotEmpty()) {
            appendLine("时间范围: ${fullTimeFmt.format(Date(logs.first().time))} ~ ${fullTimeFmt.format(Date(logs.last().time))}")
        }
        appendLine("格式: 序号 | 时间戳(ms) | 手机收到时间 | 等级 | 内容")
        appendLine("------------------------------------------------------------")
        logs.forEachIndexed { index, log ->
            append(index + 1).append(" | ")
                .append(log.time).append(" | ")
                .append(fullTimeFmt.format(Date(log.time))).append(" | ")
                .append(log.level).append(" | ")
                .appendLine(log.content.replace('\n', ' ').replace('\r', ' '))
        }
    }

    /** JSON：结构化，交给 AI 分析最省事；用 org.json 自动处理中文与转义 */
    private fun buildJson(logs: List<Log>): String {
        val root = JSONObject().apply {
            put("app", "JiangLing")
            put("exportedAt", System.currentTimeMillis())
            put("exportedAtText", fullTimeFmt.format(Date()))
            put("count", logs.size)
            val arr = JSONArray()
            logs.forEach { log ->
                arr.put(JSONObject().apply {
                    put("id", log.id)
                    put("time", log.time)
                    put("timeText", fullTimeFmt.format(Date(log.time)))
                    put("level", log.level)
                    put("content", log.content)
                })
            }
            put("logs", arr)
        }
        return root.toString(2)
    }
}
