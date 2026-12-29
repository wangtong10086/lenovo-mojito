# SPDX-FileCopyrightText: The LineageOS Project
# SPDX-License-Identifier: Apache-2.0
from fixups import BlobFixup, tune_display_boosts

# Verified Android 17 (lineage-24.0) + SM8750P GRF 202404 blob fixups against
# stock TB522FU_CN_OPEN_USER_Q32800.1_A17_ZUXOS_2.5.10.076_ST_261103.
# Note: vendor/bin/init.kernel.post_boot-memory.sh already comments out
# configure_zram_parameters on 2.5.10.076, so no zram regex fixup is needed.
def add_missing_service_user_root(file_path):
    # Android 17 host_init_verifier requires an explicit `user` on every service block.
    with open(file_path, 'r', encoding='utf-8') as f:
        lines = f.readlines()
    out = []
    i = 0
    n = len(lines)
    while i < n:
        line = lines[i]
        if line.startswith('service '):
            block = [line]
            i += 1
            # Consume backslash line continuations of the service header
            while block[-1].rstrip().endswith('\\') and i < n:
                block.append(lines[i])
                i += 1
            header_len = len(block)
            # Consume indented / blank / comment lines belonging to this service block
            while i < n and (lines[i].startswith((' ', '\t', '#')) or lines[i].strip() == ''):
                block.append(lines[i])
                i += 1
            has_user = any(
                l.lstrip().startswith('user ')
                for l in block[header_len:]
                if not l.lstrip().startswith('#')
            )
            if not has_user:
                block.insert(header_len, '    user root\n')
            out.extend(block)
        else:
            out.append(line)
            i += 1
    with open(file_path, 'w', encoding='utf-8') as f:
        f.writelines(out)


groups = {
    (
        'vendor/etc/init/hw/init.qcom.rc',
    ): BlobFixup()
        .regex_replace(
            r'\nservice qti-testscripts /system/bin/sh /product/etc/init\.qcom\.testscripts\.sh\n'
            r'    class late_start\n'
            r'    user root\n'
            r'    disabled\n'
            r'    oneshot\n'
            r'    seclabel u:r:qti-testscripts:s0\n',
            '\n',
        )
        .regex_replace(
            r'    start qti-testscripts\n',
            '',
        )
        .call(add_missing_service_user_root),
    (
        'vendor/etc/init/qms.rc',
        'vendor/etc/init/vendor.dpmd.rc',
    ): BlobFixup()
        .call(add_missing_service_user_root),
    (
        # Enable firmware sysfs fallback before async vendor module probing so
        # early remoteproc firmware requests wait for partition mounts.
        'vendor/etc/init/hw/init.qti.kernel.rc',
    ): BlobFixup()
        .regex_replace(
            r'\n    write /proc/sys/kernel/firmware_config/force_sysfs_fallback 1\n',
            '',
        )
        .regex_replace(
            r'\n    exec_start gki.modprobe\n',
            '\n    write /proc/sys/kernel/firmware_config/force_sysfs_fallback 1\n'
            '\n    exec_start gki.modprobe\n',
        ),
    (
        # Android 17 libbinder boot-token reads through stdio require lseek/fstat in seccomp sandboxes.
        'vendor/etc/seccomp_policy/qesdksec.policy',
        'vendor/etc/seccomp_policy/qsap_voiceui.policy',
        'vendor/etc/seccomp_policy/syshealthmon.policy',
    ): BlobFixup()
        .add_line_if_missing('lseek: 1'),
    (
        'vendor/etc/seccomp_policy/qwesd@2.0.policy',
        'vendor/etc/seccomp_policy/wfdhdcphalservice.policy',
    ): BlobFixup()
        .add_line_if_missing('fstat: 1'),
    (
        # Stock 2.5.10.076 displayconfig XMLs contain inline C-style // comments inside
        # <timing> blocks which fail strict XML parsing on AOSP.
        'vendor/etc/displayconfig/display_id_4630947039571902851.xml',
        'vendor/etc/displayconfig/display_id_4630947075271898515.xml',
    ): BlobFixup()
        .regex_replace(r' +//[^\n]*', ''),
    (
        # TB522FU has no FM tuner; strip the phantom fm_tuner_mic input port so
        # recording apps do not pick it as default microphone and record silence.
        'vendor/etc/audio/audio_module_config_primary.xml',
    ): BlobFixup()
        .regex_replace(
            r'        <devicePort tagName="fm_tuner_mic" [^\n]*\n'
            r'[^\n]*\n'
            r'        </devicePort>\n',
            '',
        )
        .regex_replace(r',fm_tuner_mic\b', ''),
    (
        # Disable QTI Lightning App Launch (depends on closed QTI BoostFramework)
        # so the perf HAL falls back to standard AOSP launch boost (0x1081).
        'vendor/etc/perf/perfconfigstore.xml',
    ): BlobFixup()
        .regex_replace(
            r'(<Prop Name="ro\.vendor\.perf\.lal" Value=")true(" Target="sun" />)',
            r'\1false\2',
        ),
    (
        # AOSP SurfaceFlinger does not report FPS tags to the QTI perf HAL; duplicate
        # mojito's 144 Hz Type 1 & Type 3 sun scroll boosts without an Fps qualifier and
        # add Adreno 830 GPU floor boosts (0x4280C000 + touch wake) for 4K@144Hz UI smoothness.
        'vendor/etc/perf/perfboostsconfig.xml',
    ): BlobFixup()
        .regex_replace(
            r'(        <Config\n'
            r'            Id="0x00001081" Type="1" Enable="true" Timeout="600" Target="sun"\n'
            r'            Resources="[^"]*0x42834000, 1)(, 0x4100C000)',
            r'\1, 0x4280C000, 607\2',
        )
        .regex_replace(
            r'(        <Config\n'
            r'            Id="0x00001080" Type="1" Enable="true" Target="sun" Fps="(?:120|144|180|240)"\n'
            r'[^/]*0x40CE0200, 0x0023000A)(" />)',
            r'\1,\n                       0x4280C000, 525, 0x42834000, 1\2',
        )
        .regex_replace(
            r'(        <Config\n'
            r'            Id="0x00001080" Type="1" Enable="true" Target=")sun" Fps="144"'
            r'(\n[^/]*/>\n)',
            r'\g<0>\1sun"\2',
        )
        .regex_replace(
            r'(        <Config\n'
            r'            Id="0x00001080" Type="3" Enable="true" Target="sun" Fps="144"\n'
            r'[^/]*0x40CE0200, 0x0023000A)(" />)',
            r'\1,\n                       0x4280C000, 525, 0x42834000, 1\2',
        )
        .regex_replace(
            r'(        <Config\n'
            r'            Id="0x00001080" Type="3" Enable="true" Target=")sun" Fps="144"'
            r'(\n[^/]*/>\n)',
            r'\g<0>\1sun"\2',
        ),
    (
        # ZUXOS IQesdSys is absent on AOSP; disable orphan qesdk daemons to eliminate 1-5s
        # servicemanager lazy-start spam while preserving shared libraries.
        'vendor/etc/init/qesdk-manager.rc',
        'vendor/etc/init/qesdk-secmanager.rc',
    ): BlobFixup()
        .regex_replace(r'(socket qesd(?:sec)? seqpacket 666 root system)', r'\1\n    disabled'),
    (
        # Tune SM8750P 6+2 WALT migration, Gold+Prime input boost, and RT uclamp floor
        # for smooth 4K@144Hz UI without LITTLE-core layout starvation.
        'vendor/bin/init.kernel.post_boot-sun_default_6_2.sh',
    ): BlobFixup()
        .regex_replace(
            r'echo 95 > /proc/sys/walt/sched_upmigrate\n\techo 85 > /proc/sys/walt/sched_downmigrate',
            'echo 60 > /proc/sys/walt/sched_downmigrate\n\techo 75 > /proc/sys/walt/sched_upmigrate',
        )
        .regex_replace(
            r'echo 864000 0 0 0 0 0 0 0 > /proc/sys/walt/input_boost/input_boost_freq',
            'echo 1555200 0 0 0 0 0 1804800 0 > /proc/sys/walt/input_boost/input_boost_freq',
        )
        .regex_replace(
            r'echo 100 > /proc/sys/walt/input_boost/input_boost_ms',
            'echo 200 > /proc/sys/walt/input_boost/input_boost_ms',
        )
        .regex_replace(
            r'echo 0 > /proc/sys/kernel/sched_util_clamp_min_rt_default',
            'echo 256 > /proc/sys/kernel/sched_util_clamp_min_rt_default',
        ),
    (
        # Fix 8-value write typo in stock 7-core fallback script.
        'vendor/bin/init.kernel.post_boot-sun_5_2.sh',
    ): BlobFixup()
        .regex_replace(
            r'echo 10 10 10 10 10 10 95 95 > /proc/sys/walt/sched_coloc_busy_hyst_cpu_busy_pct',
            'echo 10 10 10 10 10 95 95 > /proc/sys/walt/sched_coloc_busy_hyst_cpu_busy_pct',
        ),
    (
        # Retarget GRF 202404 vendor audio/display/power blobs to frozen _stock SONAMEs
        # so they do not resolve to incompatible Android 17 platform builds.
        'vendor/bin/hw/audiohalservice.qti',
        'vendor/lib64/hw/libaudioeffecthal.qti.so',
    ): BlobFixup()
        .replace_needed('libtinyxml2.so', 'libtinyxml2_stock.so'),
    (
        'vendor/lib64/hw/android.hardware.bluetooth.audio_sw.so',
        'vendor/lib64/libqtigefar.so',
    ): BlobFixup()
        .replace_needed(
            'android.hardware.audio.core-V2-ndk.so',
            'android.hardware.audio.core-V2-ndk_stock.so',
        ),
    (
        # QTI registers the V4 provider before its software IModule is
        # loaded. Keep both on the same version and the same QTI session.
        'vendor/lib64/hw/android.hardware.bluetooth.audio_sw.so',
        'vendor/lib64/libaudioserviceexampleimpl.so',
        'vendor/lib64/btaudio_offload_if.so',
        'vendor/lib64/hw/android.hardware.bluetooth.audio-impl-qti.so',
        'vendor/lib64/hw/audio.bluetooth_qti.default.so',
        'vendor/lib64/libbluetooth_audio_session_aidl_qti.so',
    ): BlobFixup()
        .replace_needed(
            'android.hardware.bluetooth.audio-V4-ndk.so',
            'android.hardware.bluetooth.audio-V4-ndk_stock.so',
        ),
    (
        'vendor/lib64/btaudio_offload_if.so',
        'vendor/lib64/hw/android.hardware.bluetooth.audio-impl-qti.so',
        'vendor/lib64/hw/audio.bluetooth_qti.default.so',
        'vendor/lib64/libbluetooth_audio_session_aidl_qti.so',
    ): BlobFixup()
        .replace_needed(
            'android.hardware.audio.core.sounddose-V2-ndk.so',
            'android.hardware.audio.core.sounddose-V2-ndk_stock.so',
        ),
    (
        'vendor/lib64/libaudioserviceexampleimpl.so',
        'vendor/lib64/libbluetooth_audio_session_qti.so',
        'vendor/lib64/libbluetooth_audio_session_qti_2_1.so',
        'vendor/lib64/hw/android.hardware.bluetooth.audio_sw.so',
        'vendor/lib64/hw/audio.bluetooth_qti.default.so',
    ): BlobFixup()
        .replace_needed('libaudioutils.so', 'libaudioutils_stock.so'),
    (
        'vendor/lib64/hw/libaudiocorehal.default.so',
        'vendor/lib64/hw/libaudiocorehal.qti.so',
        'vendor/lib64/libaudioplatformconverter.qti.so',
        'vendor/lib64/libaudioserviceexampleimpl.so',
    ): BlobFixup()
        .replace_needed(
            'android.hardware.audio.core-V2-ndk.so',
            'android.hardware.audio.core-V2-ndk_stock.so',
        ),
    (
        # Share one QTI singleton with PAL. libmojito_btaudio supplies
        # the default module's two AIDL metadata overloads.
        'vendor/lib64/libaudioserviceexampleimpl.so',
    ): BlobFixup()
        .replace_needed(
            'libbluetooth_audio_session_aidl.so',
            'libbluetooth_audio_session_aidl_qti.so',
        )
        .replace_needed(
            'android.hardware.bluetooth.audio-impl.so',
            'libmojito_btaudio.so',
        ),
    (
        'vendor/lib64/btaudio_offload_if.so',
    ): BlobFixup()
        .replace_needed(
            'android.hardware.bluetooth.audio-impl-qti.so',
            'libmojito_btaudio.so',
        ),
    (
        'vendor/lib64/hw/libaudiocorehal.default.so',
        'vendor/lib64/hw/libaudiocorehal.qti.so',
    ): BlobFixup()
        .replace_needed(
            'android.media.audio.common.types-V3-ndk.so',
            'android.media.audio.common.types-V3-ndk_stock.so',
        )
        .replace_needed('libaudioutils.so', 'libaudioutils_stock.so'),
    (
        'vendor/lib64/hw/libaudioeffecthal.qti.so',
    ): BlobFixup()
        .replace_needed(
            'android.media.audio.common.types-V3-ndk.so',
            'android.media.audio.common.types-V3-ndk_stock.so',
        ),
    (
        'vendor/lib64/libqtigefar.so',
        'vendor/lib64/hw/android.hardware.bluetooth.audio_sw.so',
        'vendor/lib64/soundfx/libswgamedapaidl.so',
        'vendor/lib64/soundfx/libswspatializeraidl.so',
        'vendor/lib64/libsxrservice.so',
        'vendor/lib64/libqvrservice.so',
        'vendor/lib64/soundfx/libswdapaidl.so',
        'vendor/lib64/soundfx/libquasar.so',
    ): BlobFixup()
        .replace_needed(
            'android.media.audio.common.types-V3-ndk.so',
            'android.media.audio.common.types-V3-ndk_stock.so',
        ),
    (
        'vendor/lib64/libqtigefar.so',
    ): BlobFixup()
        .remove_needed('android.hardware.audio.core-V2-ndk_stock.so')
        .remove_needed('android.media.audio.common.types-V3-ndk_stock.so'),
    (
        'vendor/lib64/libwfdmmsrc_proprietary.so',
    ): BlobFixup()
        .replace_needed(
            'android.hardware.audio.core-V2-ndk.so',
            'android.hardware.audio.core-V2-ndk_stock.so',
        )
        .replace_needed(
            'android.media.audio.common.types-V2-ndk.so',
            'android.media.audio.common.types-V2-ndk_stock.so',
        )
        .remove_needed('android.media.audio.common.types-V2-ndk_stock.so'),
    (
        'vendor/lib64/libqvrservice.so',
    ): BlobFixup()
        .replace_needed(
            'android.hardware.audio.core-V2-ndk.so',
            'android.hardware.audio.core-V2-ndk_stock.so',
        )
        .replace_needed(
            'android.hardware.graphics.allocator-V1-ndk.so',
            'android.hardware.graphics.allocator-V1-ndk_stock.so',
        ),
    (
        'vendor/lib64/libsxrservice.so',
    ): BlobFixup()
        .replace_needed(
            'android.hardware.audio.core-V2-ndk.so',
            'android.hardware.audio.core-V2-ndk_stock.so',
        )
        .replace_needed(
            'android.hardware.common-V2-ndk_platform.so',
            'android.hardware.common-V2-ndk_platform_stock.so',
        ),
    (
        'vendor/lib64/camera/components/com.qti.node.dewarp.so',
        'vendor/lib64/hw/com.qti.chi.override.so',
        'vendor/lib64/libcamximageformatutils.so',
        'vendor/lib64/libchifeature2.so',
        'vendor/lib64/vendor.qti.hardware.camera.offlinecamera-service-impl.so',
    ): BlobFixup()
        .replace_needed(
            'android.hardware.graphics.allocator-V1-ndk.so',
            'android.hardware.graphics.allocator-V1-ndk_stock.so',
        ),
    (
        'vendor/lib64/android.hardware.graphics.composer3-V3-ndk_stock.so',
        'vendor/lib64/libdolbyui.so',
        'vendor/lib64/libqcodec2_core.so',
    ): BlobFixup()
        .replace_needed(
            'android.hardware.graphics.common-V5-ndk.so',
            'android.hardware.graphics.common-V5-ndk_stock.so',
        ),
    (
        'vendor/bin/hw/android.hardware.identity-service-qti',
        'vendor/lib64/libqtiidentitycredential.so',
        'vendor/lib64/libspukeymintprovision.so',
    ): BlobFixup()
        .replace_needed(
            'android.hardware.security.keymint-V2-ndk.so',
            'android.hardware.security.keymint-V2-ndk_stock.so',
        ),
    (
        'vendor/lib64/libVoiceSdk.so',
        'vendor/lib64/libcapiv2uvvendor.so',
        'vendor/lib64/liblistensoundmodel2vendor.so',
    ): BlobFixup()
        .replace_needed('libtensorflowlite_c.so', 'libtensorflowlite_c_stock.so'),
    (
        'vendor/bin/poweropt-service',
        'vendor/lib64/libaodoptfeature.so',
        'vendor/lib64/libapengine.so',
        'vendor/lib64/libcamerapoweroptfeature.so',
        'vendor/lib64/libcamxcoreutils.so',
        'vendor/lib64/libcamxods.so',
        'vendor/lib64/libgamepoweroptfeature.so',
        'vendor/lib64/liblearningmodule.so',
        'vendor/lib64/liboffscreenpoweroptfeature.so',
        'vendor/lib64/libpowercallback.so',
        'vendor/lib64/libpowercore.so',
        'vendor/lib64/libpsmoptfeature.so',
        'vendor/lib64/libsdmclient.so',
        'vendor/lib64/libstandbyfeature.so',
        'vendor/lib64/libvideooptfeature.so',
        'vendor/lib64/soundfx/libquasar.so',
    ): BlobFixup()
        .replace_needed('libtinyxml2.so', 'libtinyxml2_stock.so'),
    (
        'vendor/bin/hw/vendor.qti.hardware.display.composer-service',
    ): BlobFixup()
        .replace_needed('libtinyxml2.so', 'libtinyxml2_stock.so')
        .replace_needed(
            'android.hardware.graphics.composer3-V3-ndk.so',
            'android.hardware.graphics.composer3-V3-ndk_stock.so',
        ),
    (
        'vendor/etc/init/hlosminkdaemon.rc',
    ): BlobFixup()
        .regex_replace('\r\n', '\n'),
    (
        'vendor/etc/seccomp_policy/codec2.vendor.ext-arm64.policy',
    ): BlobFixup()
        .regex_replace(r'(?m)^_llseek: 1\n', '')
        .regex_replace(r'(?m)^getdents64: 1\n', '')
        .add_line_if_missing('fsetxattr: 1')
        .add_line_if_missing('setsockopt: 1')
        .add_line_if_missing('sendmsg: 1')
        .add_line_if_missing('getppid: 1')
        .add_line_if_missing('uname: 1')
        .add_line_if_missing('dup3: 1')
        .add_line_if_missing('getpriority: 1')
        .add_line_if_missing('sched_get_priority_min: 1')
        .add_line_if_missing('socketpair: 1'),
    (
        'vendor/lib64/libarcsoft_video_superportrait.so',
    ): BlobFixup()
        .clear_symbol_version('AHardwareBuffer_allocate')
        .clear_symbol_version('AHardwareBuffer_describe')
        .clear_symbol_version('AHardwareBuffer_lockPlanes')
        .clear_symbol_version('AHardwareBuffer_release')
        .clear_symbol_version('AHardwareBuffer_unlock'),
    (
        # Retarget GRF 202404 Codec2 vendor services & plugins to frozen stock
        # libcodec2_*_stock.so (Android 17 ComponentStore grew by +16 bytes,
        # causing SIGSEGV in ComponentStore::reportComponentBirth on stock A15 HALs).
        'vendor/lib64/libcodec2_aidl_stock.so',
    ): BlobFixup()
        .replace_needed('libcodec2_hal_common.so', 'libcodec2_hal_common_stock.so')
        .replace_needed('libcodec2_hidl_plugin.so', 'libcodec2_hidl_plugin_stock.so')
        .replace_needed('libcodec2_vndk.so', 'libcodec2_vndk_stock.so'),
    (
        'vendor/lib64/libcodec2_hal_common_stock.so',
        'vendor/lib64/libcodec2_hidl_plugin_stock.so',
        'vendor/lib64/libsfplugin_ccodec_utils_stock.so',
    ): BlobFixup()
        .replace_needed('libcodec2_vndk.so', 'libcodec2_vndk_stock.so'),
    (
        'vendor/lib64/libcodec2_soft_common_stock.so',
    ): BlobFixup()
        .replace_needed('libcodec2_hal_common.so', 'libcodec2_hal_common_stock.so')
        .replace_needed('libcodec2_vndk.so', 'libcodec2_vndk_stock.so')
        .replace_needed('libsfplugin_ccodec_utils.so', 'libsfplugin_ccodec_utils_stock.so'),
    (
        'vendor/bin/hw/vendor.qti.media.c2@1.0-service',
        'vendor/bin/hw/vendor.qti.media.c2audio@1.0-service',
        'vendor/bin/hw/vendor.dolby.media.c2-default-service-dax',
        'vendor/bin/hw/vendor.dolby.media.c2-service-vision',
        'vendor/lib64/c2.dolby.client.so',
        'vendor/lib64/c2.dolby.store.so',
    ): BlobFixup()
        .replace_needed('libcodec2_aidl.so', 'libcodec2_aidl_stock.so')
        .replace_needed('libcodec2_hal_common.so', 'libcodec2_hal_common_stock.so')
        .replace_needed('libcodec2_vndk.so', 'libcodec2_vndk_stock.so'),
    (
        'vendor/lib64/c2.dolby.hevc.enc.so',
        'vendor/lib64/c2.dolby.vision.dec.so',
        'vendor/lib64/c2.dolby.vision.sec.dec.so',
    ): BlobFixup()
        .replace_needed('libcodec2_aidl.so', 'libcodec2_aidl_stock.so')
        .replace_needed('libcodec2_hal_common.so', 'libcodec2_hal_common_stock.so')
        .replace_needed('libcodec2_soft_common.so', 'libcodec2_soft_common_stock.so')
        .replace_needed('libcodec2_vndk.so', 'libcodec2_vndk_stock.so')
        .replace_needed('libsfplugin_ccodec_utils.so', 'libsfplugin_ccodec_utils_stock.so'),
    (
        'vendor/lib64/libcodec2_soft_ac4dec.so',
        'vendor/lib64/libcodec2_soft_ddpdec.so',
    ): BlobFixup()
        .replace_needed('libcodec2_hal_common.so', 'libcodec2_hal_common_stock.so')
        .replace_needed('libcodec2_soft_common.so', 'libcodec2_soft_common_stock.so')
        .replace_needed('libcodec2_vndk.so', 'libcodec2_vndk_stock.so'),
    (
        'vendor/lib64/libcodec2_store_dolby.so',
    ): BlobFixup()
        .replace_needed('libcodec2_hal_common.so', 'libcodec2_hal_common_stock.so')
        .replace_needed('libcodec2_vndk.so', 'libcodec2_vndk_stock.so'),
    (
        'vendor/lib64/libdolbydecoderprocessor.so',
        'vendor/lib64/libqc2audio_base.so',
        'vendor/lib64/libqc2audio_basecodec.so',
        'vendor/lib64/libqc2audio_core.so',
        'vendor/lib64/libqc2audio_hooks.so',
        'vendor/lib64/libqc2audio_hwaudiocodec.so',
        'vendor/lib64/libqc2audio_platform.so',
        'vendor/lib64/libqc2audio_swaudiocodec.so',
        'vendor/lib64/libqc2audio_utils.so',
        'vendor/lib64/libqc2vppfilter.so',
        'vendor/lib64/libqcodec2_base.so',
        'vendor/lib64/libqcodec2_basecodec.so',
        'vendor/lib64/libqcodec2_core.so',
        'vendor/lib64/libqcodec2_cvpfilter.so',
        'vendor/lib64/libqcodec2_filterbase.so',
        'vendor/lib64/libqcodec2_hooks.so',
        'vendor/lib64/libqcodec2_imgtxrfilter.so',
        'vendor/lib64/libqcodec2_mockfilter.so',
        'vendor/lib64/libqcodec2_platform.so',
        'vendor/lib64/libqcodec2_streaminteg_filter.so',
        'vendor/lib64/libqcodec2_utils.so',
        'vendor/lib64/libqcodec2_v4l2codec.so',
        'vendor/lib64/libvideotxr.so',
    ): BlobFixup()
        .replace_needed('libcodec2_vndk.so', 'libcodec2_vndk_stock.so'),
}  # fmt: skip


FIXUPS = {}
for paths, handler in groups.items():
    for path in paths:
        FIXUPS.setdefault(path, BlobFixup()).operations.extend(handler.operations)
FIXUPS['vendor/etc/perf/perfboostsconfig.xml'].call(tune_display_boosts)
