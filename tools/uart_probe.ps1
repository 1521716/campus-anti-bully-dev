# =============================================================================
#  uart_probe.ps1  ——  串口 AT 快速探测
#
#  用途：用杜邦线把 4G 模块的 UART 接到 USB-TTL 后，发 AT 没反应时，
#        自动在多个常见波特率下轮流发 "AT"，看哪个能收到回显。
#
#  用法（先关掉串口助手，否则端口被占用）：
#     powershell -ExecutionPolicy Bypass -File tools\uart_probe.ps1 -Port COM13
#
#  可选参数：
#     -Port    串口号，默认 COM13
#     -Cmd     要发的命令，默认 AT
#     -Baud    波特率列表，默认 115200,9600,57600,38400,19200
# =============================================================================

param(
    [string]$Port = "COM13",
    [string]$Cmd  = "AT",
    [int[]]$Baud  = @(115200, 9600, 57600, 38400, 19200)
)

Write-Host ""
Write-Host "==============================================" -ForegroundColor Cyan
Write-Host " 串口 AT 探测   port=$Port   cmd=$Cmd" -ForegroundColor Cyan
Write-Host "==============================================" -ForegroundColor Cyan

# ---- 1. 端口是否存在 -------------------------------------------------------
$available = [System.IO.Ports.SerialPort]::GetPortNames()
if ($available -notcontains $Port) {
    Write-Host ""
    Write-Host "[X] 端口 $Port 不存在。" -ForegroundColor Red
    Write-Host "    当前系统可用端口: $($available -join ', ')" -ForegroundColor Red
    Write-Host "    请先用插拔法确认你的 USB-TTL 是哪一个。" -ForegroundColor Red
    exit 1
}

# ---- 2. 逐个波特率尝试 -----------------------------------------------------
$hit = $null
foreach ($b in $Baud) {
    Write-Host ""
    Write-Host "--- 尝试 $b bps ---" -ForegroundColor Yellow

    $sp = New-Object System.IO.Ports.SerialPort $Port, $b, 'None', 8, 'One'
    $sp.ReadTimeout  = 1500
    $sp.WriteTimeout = 1000

    try {
        $sp.Open()
    }
    catch {
        Write-Host "    [X] 打开失败: $($_.Exception.Message)" -ForegroundColor Red
        if ($_.Exception.Message -match '拒绝|denied') {
            Write-Host "    -> 端口被占用。请先关闭串口助手 / SSCOM / XCOM 等软件再跑本脚本。" -ForegroundColor Red
        }
        $sp.Dispose()
        exit 2
    }

    # 打开后清一次缓冲，避免收到上次残留
    Start-Sleep -Milliseconds 300
    try { $sp.DiscardInBuffer() } catch { }

    try {
        $sp.Write("$Cmd`r`n")
        Write-Host "    [TX] $Cmd\r\n"
    }
    catch {
        Write-Host "    [X] 发送失败: $($_.Exception.Message)" -ForegroundColor Red
    }

    Start-Sleep -Milliseconds 1000

    $n = 0
    try { $n = $sp.BytesToRead } catch { $n = 0 }

    if ($n -gt 0) {
        $buf = New-Object byte[] $n
        [void]$sp.Read($buf, 0, $n)

        $hex = ($buf | ForEach-Object { $_.ToString('X2') }) -join ' '
        $asc = -join ($buf | ForEach-Object {
            if ($_ -ge 32 -and $_ -lt 127) { [char]$_ } else { '.' }
        })

        Write-Host "    [RX] 收到 $n 字节" -ForegroundColor Green
        Write-Host "    HEX  : $hex"
        Write-Host "    ASCII: $asc"
        $hit = $b
    }
    else {
        Write-Host "    [RX] 0 字节，无响应" -ForegroundColor DarkGray
    }

    try { $sp.Close() } catch { }
    $sp.Dispose()

    if ($hit) { break }
}

# ---- 3. 汇总 ---------------------------------------------------------------
Write-Host ""
Write-Host "==============================================" -ForegroundColor Cyan
if ($hit) {
    Write-Host " 成功：波特率 $hit 有响应。" -ForegroundColor Green
    Write-Host " 接下来把串口助手也设成 $hit，8N1，勾选发送新行。" -ForegroundColor Green
    Write-Host "==============================================" -ForegroundColor Cyan
    exit 0
}

Write-Host " 全部波特率都无响应 —— 问题在物理层，不在软件。" -ForegroundColor Red
Write-Host "==============================================" -ForegroundColor Cyan
Write-Host ""
Write-Host " 按这个顺序查：" -ForegroundColor Yellow
Write-Host ""
Write-Host "  1) 回环测试（先证明 USB-TTL 自身没坏）"
Write-Host "     把 USB-TTL 的 TX 和 RX 两个针用一根线短接，"
Write-Host "     然后在串口助手里发 AT —— 应该能收到自己发的 AT。"
Write-Host "     收不到 = USB-TTL 或驱动有问题，跟 4G 模块无关。"
Write-Host ""
Write-Host "  2) TX/RX 必须交叉"
Write-Host "     板子 TXD  ->  TTL 的 RXD"
Write-Host "     板子 RXD  ->  TTL 的 TXD"
Write-Host "     GND       ->  GND"
Write-Host "     TX 接 TX 是新手最常犯的错，完全没反应。"
Write-Host ""
Write-Host "  3) 板载 USB 转串口在抢同一路 UART（最容易被忽略）"
Write-Host "     如果开发板的 USB 线还插在电脑上，板载 CH340 和你的外部 TTL"
Write-Host "     会同时驱动同一对 UART 引脚，两个 TX 对顶，信号直接失效。"
Write-Host "     做法：拔掉开发板的 USB 数据线，改用充电头给板子供电。"
Write-Host ""
Write-Host "  4) 模块没开机"
Write-Host "     看板子上的电源灯和网络灯有没有亮。"
Write-Host "     部分板子需要按住 PWRKEY 约 1 秒才会开机。"
Write-Host ""
Write-Host "  5) 电平不匹配"
Write-Host "     模块侧 UART 若是 1.8V 域，CH340 在 3.3V 下识别不到高电平，"
Write-Host "     表现就是完全收不到。查板子说明书确认排针电平。"
Write-Host ""
exit 3
