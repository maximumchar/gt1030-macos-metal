#!/usr/bin/env python3
"""Fetch NVIDIA GP108 firmware blobs from upstream linux-firmware."""

import os
import urllib.request

BASE_URLS = [
    "https://git.kernel.org/pub/scm/linux/kernel/git/firmware/linux-firmware.git/plain",
    "https://gitlab.com/kernel-firmware/linux-firmware/-/raw/main",
]

# Exact GP108 mapping from upstream linux-firmware WHENCE (resolving gp102 symlinks).
FILES = {
    "acr/bl.bin": "nvidia/gp102/acr/bl.bin",
    "acr/ucode_load.bin": "nvidia/gp102/acr/ucode_load.bin",
    "acr/ucode_unload.bin": "nvidia/gp102/acr/ucode_unload.bin",
    "acr/unload_bl.bin": "nvidia/gp102/acr/unload_bl.bin",
    "sec2/desc.bin": "nvidia/gp102/sec2/desc-1.bin",
    "sec2/image.bin": "nvidia/gp102/sec2/image-1.bin",
    "sec2/sig.bin": "nvidia/gp102/sec2/sig-1.bin",
    "nvdec/scrubber.bin": "nvidia/gp102/nvdec/scrubber.bin",
    "gr/fecs_bl.bin": "nvidia/gp108/gr/fecs_bl.bin",
    "gr/fecs_data.bin": "nvidia/gp108/gr/fecs_data.bin",
    "gr/fecs_inst.bin": "nvidia/gp108/gr/fecs_inst.bin",
    "gr/fecs_sig.bin": "nvidia/gp108/gr/fecs_sig.bin",
    "gr/gpccs_bl.bin": "nvidia/gp108/gr/gpccs_bl.bin",
    "gr/gpccs_data.bin": "nvidia/gp108/gr/gpccs_data.bin",
    "gr/gpccs_inst.bin": "nvidia/gp108/gr/gpccs_inst.bin",
    "gr/gpccs_sig.bin": "nvidia/gp108/gr/gpccs_sig.bin",
    "gr/sw_bundle_init.bin": "nvidia/gp108/gr/sw_bundle_init.bin",
    "gr/sw_ctx.bin": "nvidia/gp108/gr/sw_ctx.bin",
    "gr/sw_method_init.bin": "nvidia/gp108/gr/sw_method_init.bin",
    "gr/sw_nonctx.bin": "nvidia/gp108/gr/sw_nonctx.bin",
}


def main() -> None:
    script_dir = os.path.dirname(os.path.abspath(__file__))
    out_root = os.path.abspath(os.path.join(script_dir, "..", "firmware", "gp108"))

    for rel_dst, remote_src in FILES.items():
        dst_path = os.path.join(out_root, rel_dst)
        os.makedirs(os.path.dirname(dst_path), exist_ok=True)
        data = None
        last_err = None
        for base_url in BASE_URLS:
            url = f"{base_url}/{remote_src}"
            req = urllib.request.Request(url, headers={"User-Agent": "curl/8.7.1"})
            try:
                with urllib.request.urlopen(req, timeout=30) as resp:
                    data = resp.read()
                break
            except Exception as err:
                last_err = err
        if data is None:
            raise RuntimeError(f"failed to fetch {remote_src}: {last_err}")
        with open(dst_path, "wb") as f:
            f.write(data)
        print(f"{rel_dst:26s} <- {remote_src:34s} ({len(data)} bytes)")


if __name__ == "__main__":
    main()
