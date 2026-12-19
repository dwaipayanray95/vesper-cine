"""Small fp16-friendly U-Net for NPU spatial noise reduction (~0.5 M params).

Uses only NPU-friendly ops: conv, relu, add, concat, bilinear resize, pixel_shuffle.
No group norm, layer norm, softmax, or dynamic shapes.
"""
from __future__ import annotations

try:
    import torch
    import torch.nn as nn
    import torch.nn.functional as F
except ImportError as exc:  # pragma: no cover - optional dependency
    raise ImportError("PyTorch is required for tools/npu/model.py (run in Google Colab).") from exc


class ConvRelu(nn.Module):
    def __init__(self, in_ch: int, out_ch: int, kernel_size: int = 3, stride: int = 1):
        super().__init__()
        pad = kernel_size // 2
        self.conv = nn.Conv2d(in_ch, out_ch, kernel_size, stride=stride, padding=pad, bias=True)
        self.act = nn.ReLU(inplace=True)

    def forward(self, x: torch.Tensor) -> torch.Tensor:
        return self.act(self.conv(x))


class VesperNrUNet(nn.Module):
    """Residual 3-level U-Net predicting the denoised image in Anscombe space.

    Default base_ch=32 gives ~0.48 M parameters.
    Supports 4-channel (R, G, B, alpha) or 5-channel (+ noise map) inputs.
    """

    def __init__(self, in_ch: int = 4, out_ch: int = 4, base_ch: int = 32):
        super().__init__()
        c1, c2, c3 = base_ch, base_ch * 2, base_ch * 3

        self.enc1 = nn.Sequential(ConvRelu(in_ch, c1), ConvRelu(c1, c1))
        self.down1 = nn.Conv2d(c1, c1, kernel_size=2, stride=2, bias=True)

        self.enc2 = nn.Sequential(ConvRelu(c1, c2), ConvRelu(c2, c2))
        self.down2 = nn.Conv2d(c2, c2, kernel_size=2, stride=2, bias=True)

        self.bot = nn.Sequential(ConvRelu(c2, c3), ConvRelu(c3, c3))

        self.up2 = nn.Sequential(
            nn.Conv2d(c3, c2 * 4, kernel_size=1, bias=True),
            nn.PixelShuffle(2),
        )
        self.dec2 = nn.Sequential(ConvRelu(c2 + c2, c2), ConvRelu(c2, c2))

        self.up1 = nn.Sequential(
            nn.Conv2d(c2, c1 * 4, kernel_size=1, bias=True),
            nn.PixelShuffle(2),
        )
        self.dec1 = nn.Sequential(ConvRelu(c1 + c1, c1), ConvRelu(c1, c1))

        self.head = nn.Conv2d(c1, out_ch, kernel_size=3, padding=1, bias=True)
        self.in_ch = in_ch
        self.out_ch = out_ch

    def forward(self, x: torch.Tensor) -> torch.Tensor:
        # Expect NCHW inside PyTorch; export wrapper transposes NHWC <-> NCHW.
        e1 = self.enc1(x)
        e2 = self.enc2(F.relu(self.down1(e1), inplace=True))
        b = self.bot(F.relu(self.down2(e2), inplace=True))

        d2 = self.up2(b)
        if d2.shape[2:] != e2.shape[2:]:
            d2 = F.interpolate(d2, size=e2.shape[2:], mode="bilinear", align_corners=False)
        d2 = self.dec2(torch.cat([d2, e2], dim=1))

        d1 = self.up1(d2)
        if d1.shape[2:] != e1.shape[2:]:
            d1 = F.interpolate(d1, size=e1.shape[2:], mode="bilinear", align_corners=False)
        d1 = self.dec1(torch.cat([d1, e1], dim=1))

        residual = self.head(d1)
        if self.in_ch == self.out_ch:
            return x + residual
        return x[:, : self.out_ch, :, :] + residual


class NHWCWrapper(nn.Module):
    """Wraps a PyTorch NCHW model for fixed-shape NHWC .tflite export."""

    def __init__(self, core: nn.Module):
        super().__init__()
        self.core = core

    def forward(self, x_nhwc: torch.Tensor) -> torch.Tensor:
        x = x_nhwc.permute(0, 3, 1, 2)
        y = self.core(x)
        return y.permute(0, 2, 3, 1)


def count_parameters(model: nn.Module) -> int:
    return sum(p.numel() for p in model.parameters() if p.requires_grad)
