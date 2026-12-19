#!/usr/bin/env python3
"""Root, socket-activated executor for a deliberately tiny control allowlist."""
from __future__ import annotations

import json
import math
from pathlib import Path
import re
import socket
import struct
import subprocess
import uuid

MAXIMUM_REQUEST=8192
MAXIMUM_RESPONSE=64*1024  # Matches the gateway's seqpacket receive bound.
SESSION_ID=re.compile(r"^[a-f0-9]{32}$")
CALIBRATION_TOOL=["/usr/lib/nuvo-depth/nuvo-calibration"]


def calibration_session(request: dict) -> str:
    value=request.get("session_id")
    if not isinstance(value,str) or not SESSION_ID.fullmatch(value):
        raise ValueError("invalid calibration session")
    return value


def execute(request: dict) -> dict:
    operation=request.get("operation")
    timeout=30
    input_value=None
    # APT/provisioning owns configuration while installing. Read-only status and
    # authentication remain available; no competing web mutation may run.
    state=Path("/var/lib/nuvo-depth-setup/state.json")
    if state.is_file() and json.loads(state.read_text()).get("phase") in {"installing","configuring"} and operation not in {"setup.authenticate","setup.status","calibration.status","diagnostics.status","transport.status","usb.status"}:
        raise ValueError("installation in progress; wait before changing configuration")
    if operation == 'diagnostics.status':
        if set(request) != {'operation'}:
            raise ValueError('Diagnostics takes no paths, commands or arbitrary fields')
        command = ['/usr/bin/nuvoctl','diagnostics','--json']
    elif operation == 'usb.status':
        if set(request)!={'operation'}: raise ValueError('USB status takes no configuration fields')
        command=['/usr/bin/nuvoctl','usb','status']
    elif operation in {"setup.authenticate","setup.owner","setup.status"}:
        field="secret" if operation=="setup.authenticate" else "password"
        expected={"operation"} if operation=="setup.status" else {"operation",field}
        if set(request)!=expected or operation!="setup.status" and (not isinstance(request[field],str) or not 1<=len(request[field])<=256):
            raise ValueError("invalid setup authentication request")
        command=["/usr/bin/nuvo-setup","auth"]
        input_value=json.dumps(request,separators=(",",":"))
    elif operation=="transport.stage":
        if (set(request)-{"operation","preference","wifi_enabled","physical_confirmation"}
                or not ({"preference","wifi_enabled"}&set(request))):
            raise ValueError("invalid transport patch fields")
        command=["/usr/bin/nuvoctl","transport","stage"]
        if "preference" in request:
            mode=request["preference"]
            if not isinstance(mode,str) or mode not in {"auto","wifi","ethernet","usb","both","off"}:
                raise ValueError("invalid transport preference")
            command.append(mode)
        if "wifi_enabled" in request:
            if type(request["wifi_enabled"]) is not bool: raise ValueError("wifi_enabled must be boolean")
            command.extend(["--wifi-enabled",str(request["wifi_enabled"]).lower()])
        if "physical_confirmation" in request and type(request["physical_confirmation"]) is not bool:
            raise ValueError("physical_confirmation must be boolean")
        if request.get("physical_confirmation") is True: command.append("--physical-confirmation")
    elif operation in {"transport.confirm","transport.rollback","transport.status"}:
        if set(request)!={"operation"}: raise ValueError("invalid transport operation fields")
        command=["/usr/bin/nuvoctl","transport",operation.split(".")[1]]
    elif operation=="encoding.update":
        value=request.get("configuration")
        if not isinstance(value,dict): raise ValueError("encoding configuration must be an object")
        allowed={"schema_version","mode","codec","source","width","height","cadence_hz","bitrate_bps","jpeg_quality","keyframe_interval","threads","low_latency","preset"}
        if set(value)!=allowed: raise ValueError("encoding configuration fields are incomplete or unknown")
        if value.get("schema_version")!=1 or value.get("mode") not in {"raw","encoded","both"} or value.get("codec") not in {"h264","jpeg"} or value.get("source") not in {"left_rectified","right_rectified","left_color","right_color","disparity","depth","left_mono","right_mono","left_rgb","right_rgb","left_rectified_rgb","right_rectified_rgb","rectified_stereo","rectified_stereo_rgb","raw_stereo"} or value.get("preset") not in {"ultrafast","superfast","veryfast","faster","fast"}:
            raise ValueError("invalid encoding configuration")
        numbers=("width","height","cadence_hz","bitrate_bps","jpeg_quality","keyframe_interval","threads")
        if any(isinstance(value.get(name),bool) or not isinstance(value.get(name),int) for name in numbers) or not isinstance(value.get("low_latency"),bool):
            raise ValueError("invalid encoding configuration types")
        command=["/usr/bin/nuvoctl","encoding","set",
                 "--mode",value["mode"],"--codec",value["codec"],"--source",value["source"],
                 "--width",str(value["width"]),"--height",str(value["height"]),
                 "--cadence-hz",str(value["cadence_hz"]),"--bitrate-bps",str(value["bitrate_bps"]),
                 "--jpeg-quality",str(value["jpeg_quality"]),"--keyframe-interval",str(value["keyframe_interval"]),
                 "--threads",str(value["threads"]),"--low-latency",str(value["low_latency"]).lower(),
                 "--preset",value["preset"]]
    elif operation=="stereo.update":
        value=request.get("configuration")
        if not isinstance(value,dict) or len(json.dumps(value))>4096:
            raise ValueError("invalid stereo configuration")
        command=["/usr/bin/nuvoctl","stereo","set","--json",
                 json.dumps(value,separators=(",",":"))]
    elif operation=="exposure.update":
        value=request.get("configuration")
        if not isinstance(value,dict) or len(json.dumps(value))>4096:
            raise ValueError("invalid exposure configuration")
        command=["/usr/bin/nuvoctl","exposure","set","--json",
                 json.dumps(value,separators=(",",":"))]
    elif operation=="calibration.create":
        if set(request)!={"operation","configuration"}:
            raise ValueError("calibration create fields are incomplete or unknown")
        value=request.get("configuration")
        if not isinstance(value,dict) or len(json.dumps(value))>6144:
            raise ValueError("invalid calibration session configuration")
        command=CALIBRATION_TOOL+["web-create","--state-root","/var/lib/nuvo-depth",
                                  "--configuration-json",json.dumps(value,separators=(",",":"))]
    elif operation=="calibration.status":
        if set(request)!={"operation","session_id"}:
            raise ValueError("calibration status fields are incomplete or unknown")
        session=calibration_session(request)
        command=CALIBRATION_TOOL+["web-status","--state-root","/var/lib/nuvo-depth",
                                  "--session",session]
    elif operation=="calibration.capture":
        if set(request)!={"operation","session_id"}:
            raise ValueError("calibration capture fields are incomplete or unknown")
        session=calibration_session(request)
        capture=uuid.uuid4().hex[:16]
        command=CALIBRATION_TOOL+["web-capture","--state-root","/var/lib/nuvo-depth",
                                  "--session",session,"--capture",capture,
                                  "--request-root","/run/nuvo-depth/calibration/requests",
                                  "--wait-seconds","8"]
        timeout=15
    elif operation=="calibration.solve":
        if set(request)!={"operation","session_id"}:
            raise ValueError("calibration solve fields are incomplete or unknown")
        session=calibration_session(request)
        command=CALIBRATION_TOOL+["web-solve","--state-root","/var/lib/nuvo-depth",
                                  "--session",session]
        timeout=300
    elif operation=="calibration.activate":
        if set(request)!={"operation","session_id"}:
            raise ValueError("calibration activate fields are incomplete or unknown")
        session=calibration_session(request)
        command=CALIBRATION_TOOL+["web-activate","--state-root","/var/lib/nuvo-depth",
                                  "--session",session,"--restart-depth-service"]
        timeout=240
    elif operation=="calibration.rollback":
        if set(request)!={"operation"}:
            raise ValueError("calibration rollback fields are unknown")
        command=CALIBRATION_TOOL+["web-rollback","--state-root","/var/lib/nuvo-depth",
                                  "--restart-depth-service"]
        timeout=240
    else: raise ValueError("operation is not in the system-agent allowlist")
    if operation in {"encoding.update","stereo.update","exposure.update"}:
        expected=request.get("expected_revision")
        if not isinstance(expected,str) or not re.fullmatch(r'"[a-f0-9]{64}"',expected):
            raise ValueError("configuration update requires a strong expected revision")
        command.extend(["--if-match",expected])
    options={"input":input_value} if input_value is not None else {}
    completed=subprocess.run(command,capture_output=True,text=True,timeout=timeout,check=False,**options)
    if completed.returncode==3 and operation in {"encoding.update","stereo.update","exposure.update"}:
        return {"status":"error","error_code":"precondition_failed",
                "error":"configuration changed; reload before saving"}
    if completed.returncode!=0: raise RuntimeError(completed.stderr.strip() or "control command failed")
    result=json.loads(completed.stdout)
    if operation.startswith("calibration.") and isinstance(result,dict) and isinstance(result.get("captures"),list):
        # The device store retains the full session. The live console needs the
        # newest detection plus compact summaries, not hundreds of repeated
        # camera telemetry records. Keep response size within the transport bound.
        history=result["captures"]
        cells=set()
        for item in history:
            metric=item.get("quality",{}).get("left") if item.get("accepted") else None
            if not isinstance(metric,dict): continue
            x,y=metric.get("center_x"),metric.get("center_y")
            if (not isinstance(x,(int,float)) or not isinstance(y,(int,float)) or
                    not math.isfinite(x) or not math.isfinite(y)): continue
            cells.add(max(0,min(2,math.floor(y*3)))*3+max(0,min(2,math.floor(x*3))))
        coverage={**result.get("coverage",{}),"occupied_cell_indices":sorted(cells)}
        start_index=max(0,len(history)-40)
        summaries=[]
        for index,item in enumerate(history[start_index:],start=start_index+1):
            quality=item.get("quality") if isinstance(item.get("quality"),dict) else {}
            left_q=quality.get("left") if isinstance(quality.get("left"),dict) else None
            right_q=quality.get("right") if isinstance(quality.get("right"),dict) else None
            lx=left_q.get("center_x") if left_q else None
            ly=left_q.get("center_y") if left_q else None
            summaries.append({
                "index":index,
                "capture_id":str(item.get("capture_id","")),
                "accepted":bool(item.get("accepted",False)),
                "common_corners":int(item.get("common_corners",0)),
                "reasons":list(item.get("reasons",[])),
                "center_x":round(float(lx),4) if isinstance(lx,(int,float)) and math.isfinite(lx) else None,
                "center_y":round(float(ly),4) if isinstance(ly,(int,float)) and math.isfinite(ly) else None,
                "corner_counts_left":list(left_q.get("corner_counts",[0,0,0,0])) if left_q else [0,0,0,0],
                "corner_counts_right":list(right_q.get("corner_counts",[0,0,0,0])) if right_q else [0,0,0,0],
                "max_radius_left":round(float(left_q.get("max_radius_fraction",0.0)),4) if left_q else 0.0,
                "max_radius_right":round(float(right_q.get("max_radius_fraction",0.0)),4) if right_q else 0.0,
            })
        result={**result,"captures":history[-1:],"capture_summaries":summaries,
                "capture_history_total":len(history),
                "capture_history_included":min(len(history),1),
                "capture_history_truncated":len(history)>1,"coverage":coverage}
        while summaries and len(json.dumps({"status":"ok","result":result},sort_keys=True,separators=(",",":")).encode())>MAXIMUM_RESPONSE-2048:
            summaries.pop(0)
    return {"status":"ok","result":result}


def encode_response(response: dict) -> bytes:
    payload=json.dumps(response,sort_keys=True,separators=(",",":")).encode()
    if len(payload)>MAXIMUM_RESPONSE:
        payload=json.dumps({"status":"error","error_code":"response_too_large",
                            "error":"Control response exceeds the transport limit; inspect device state before retrying."},
                           separators=(",",":")).encode()
    return payload


def main() -> None:
    connection=socket.fromfd(0,socket.AF_UNIX,socket.SOCK_SEQPACKET)
    credentials=connection.getsockopt(socket.SOL_SOCKET,socket.SO_PEERCRED,struct.calcsize("3i"))
    pid,uid,gid=struct.unpack("3i",credentials)
    data=connection.recv(MAXIMUM_REQUEST+1)
    try:
        if len(data)>MAXIMUM_REQUEST: raise ValueError("control request exceeds bound")
        request=json.loads(data)
        response=execute(request); response["peer"]={"pid":pid,"uid":uid,"gid":gid}
    except Exception as error:
        response={"status":"error","error":str(error)}
    connection.send(encode_response(response))


if __name__=="__main__": main()
