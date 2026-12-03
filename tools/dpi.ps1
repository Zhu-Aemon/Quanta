Add-Type -AssemblyName System.Windows.Forms
Add-Type -AssemblyName System.Drawing
$b = [System.Windows.Forms.Screen]::PrimaryScreen.Bounds
Write-Output ("screen=" + $b.Width + "x" + $b.Height)
$font = New-Object System.Drawing.Font("Consolas", 15)
Write-Output ("dpi=" + [math]::Round($font.SizeInPoints, 1))
# 用户 DPI 缩放（注册表）
$dpi = (Get-ItemProperty -Path 'HKCU:\Control Panel\Desktop\WindowMetrics' -Name AppliedDPI -ErrorAction SilentlyContinue).AppliedDPI
Write-Output ("applied_dpi=" + $dpi)
