# Script to create a merged binary file from individual ESP32 binaries
# This creates a single .bin file that can be flashed to address 0x0

param(
    [string]$OutputPath = "build\merged_firmware.bin",
    [string]$FlashSizeBytes = "16MB"
)

# Convert flash size to bytes
$flashSizeMap = @{
    "2MB"  = 0x200000
    "4MB"  = 0x400000
    "8MB"  = 0x800000
    "16MB" = 0x1000000
    "32MB" = 0x2000000
}

if (-not $flashSizeMap.ContainsKey($FlashSizeBytes)) {
    Write-Host "❌ Invalid flash size. Valid options: $($flashSizeMap.Keys -join ', ')" -ForegroundColor Red
    exit 1
}

$totalSize = $flashSizeMap[$FlashSizeBytes]
Write-Host "📦 Creating merged binary for $FlashSizeBytes flash ($([math]::Round($totalSize/1MB)) MB)..." -ForegroundColor Cyan

# Create empty binary array filled with 0xFF (erased flash state)
$merged = [byte[]]::new($totalSize)
for ($i = 0; $i -lt $merged.Length; $i++) {
    $merged[$i] = 0xFF
}

# Define binaries to merge
$binaries = @(
    @{ File = "build\bootloader\bootloader.bin";        Offset = 0x0;       Name = "Bootloader" },
    @{ File = "build\partition_table\partition-table.bin"; Offset = 0x8000;   Name = "Partition Table" },
    @{ File = "build\ota_data_initial.bin";             Offset = 0xd000;    Name = "OTA Data" },
    @{ File = "build\xingzhi.bin";                      Offset = 0x20000;   Name = "App (xingzhi)" },
    @{ File = "build\xiaozhi.bin";                      Offset = 0x20000;   Name = "App (xiaozhi)" },
    @{ File = "build\generated_assets.bin";             Offset = 0x800000;  Name = "Assets" }
)

# Find and merge available binaries
$foundBinaries = 0
foreach ($binary in $binaries) {
    if (Test-Path $binary.File) {
        $fileSize = (Get-Item $binary.File).Length
        $fileSizeKB = [math]::Round($fileSize / 1KB, 1)
        Write-Host "  ✓ $($binary.Name): $($binary.File) → offset 0x$($binary.Offset.ToString('X'))" -ForegroundColor Green
        Write-Host "    Size: $fileSize bytes ($fileSizeKB KB)" -ForegroundColor DarkGray
        
        # Check for overlap
        $endOffset = $binary.Offset + $fileSize
        if ($endOffset -gt $totalSize) {
            Write-Host "    ⚠️  Warning: Binary extends past flash end!" -ForegroundColor Yellow
        }
        
        # Read and write binary at offset
        $fileData = [System.IO.File]::ReadAllBytes($binary.File)
        [Array]::Copy($fileData, 0, $merged, $binary.Offset, $fileData.Length)
        $foundBinaries++
    }
}

if ($foundBinaries -eq 0) {
    Write-Host "❌ No binaries found in build directory" -ForegroundColor Red
    exit 1
}

Write-Host ""
Write-Host "Found $foundBinaries binary file(s)" -ForegroundColor Cyan

# Write merged binary
$outputDir = Split-Path $OutputPath -Parent
if (-not (Test-Path $outputDir)) {
    New-Item -ItemType Directory -Path $outputDir -Force | Out-Null
}

[System.IO.File]::WriteAllBytes($OutputPath, $merged)
$outputSize = (Get-Item $OutputPath).Length
$outputSizeKB = [math]::Round($outputSize / 1KB, 1)

Write-Host ""
Write-Host "✅ Merged binary created successfully!" -ForegroundColor Green
Write-Host "   📁 Output: $OutputPath" -ForegroundColor Cyan
Write-Host "   📊 Size: $outputSize bytes ($outputSizeKB KB)" -ForegroundColor Cyan
Write-Host ""
Write-Host "🔧 To flash this merged binary (requires esptool):" -ForegroundColor Yellow
Write-Host "   python -m esptool --chip esp32s3 -p COM41 write_flash 0x0 $OutputPath" -ForegroundColor Gray
Write-Host ""
