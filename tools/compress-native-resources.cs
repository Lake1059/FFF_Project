// 单文件发布辅助：把原生 DLL 以 Brotli 压缩到 obj 目录供 EmbeddedResource 使用，
// 并生成 manifest（文件名|原始长度|SHA-256）供宿主启动时校验是否需要重新解压。
// 用法：dotnet run compress-native-resources.cs -- <输出目录> <输入文件列表>
using System;
using System.Collections.Generic;
using System.IO;
using System.IO.Compression;
using System.Linq;
using System.Security.Cryptography;
using System.Text;

if (args.Length < 2)
{
    Console.Error.WriteLine("usage: compress-native-resources.cs <output-directory> <input-file-list>");
    return 2;
}

var outputDirectory = args[0];
var inputFileList = args[1];
Directory.CreateDirectory(outputDirectory);

var files = File.ReadAllLines(inputFileList)
    .Select(line => line.Trim())
    .Where(line => line.Length > 0)
    .Distinct(StringComparer.OrdinalIgnoreCase)
    .ToList();
var manifestLines = new List<string>();

foreach (var source in files)
{
    if (!File.Exists(source))
    {
        Console.Error.WriteLine($"Native resource not found: {source}");
        return 3;
    }
    var name = Path.GetFileName(source);
    var destination = Path.Combine(outputDirectory, name + ".br");
    // Always recompress: the manifest below is computed from the current source,
    // while an mtime-only check could reuse a stale .br and produce a manifest
    // whose hash/length no longer matches the embedded bytes.
    using (var input = File.OpenRead(source))
    using (var output = File.Create(destination))
    using (var brotli = new BrotliStream(output, new BrotliCompressionOptions { Quality = 11 }, leaveOpen: false))
    {
        input.CopyTo(brotli);
    }
    string hash;
    using (var sha = SHA256.Create())
    using (var input = File.OpenRead(source))
    {
        hash = Convert.ToHexString(sha.ComputeHash(input)).ToLowerInvariant();
    }
    manifestLines.Add($"{name}|{new FileInfo(source).Length}|{hash}");
}

manifestLines.Sort(StringComparer.Ordinal);
File.WriteAllLines(Path.Combine(outputDirectory, "manifest"), manifestLines, new UTF8Encoding(false));
return 0;
