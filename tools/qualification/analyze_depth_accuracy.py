#!/usr/bin/env python3
from __future__ import annotations

import argparse
import csv
import json
import math
from pathlib import Path
import statistics


def analyze(path: Path, maximum_rmse_m: float, maximum_bias_m: float,
            minimum_coverage: float) -> dict:
    if not (math.isfinite(maximum_rmse_m) and maximum_rmse_m >= 0):
        raise ValueError("maximum_rmse_m must be finite and non-negative")
    if not (math.isfinite(maximum_bias_m) and maximum_bias_m >= 0):
        raise ValueError("maximum_bias_m must be finite and non-negative")
    if not (math.isfinite(minimum_coverage) and 0.0 <= minimum_coverage <= 1.0):
        raise ValueError("minimum_coverage must be in [0, 1]")
    with path.open(newline="",encoding="utf-8") as source:
        reader=csv.DictReader(source)
        if not reader.fieldnames or "target_m" not in reader.fieldnames or "measured_m" not in reader.fieldnames:
            raise ValueError("accuracy CSV must contain target_m and measured_m columns")
        rows=list(reader)
    if not rows: raise ValueError("accuracy CSV is empty")
    total=len(rows); errors=[]
    for row in rows:
        if row.get("valid","1").lower() not in {"1","true","yes"}: continue
        try:
            target=float(row["target_m"]); measured=float(row["measured_m"])
        except (TypeError,ValueError) as error:
            raise ValueError("accuracy CSV contains non-numeric target_m or measured_m") from error
        if math.isfinite(target) and math.isfinite(measured) and target>0 and measured>0: errors.append(measured-target)
    coverage=len(errors)/total
    bias=statistics.fmean(errors) if errors else None
    rmse=math.sqrt(statistics.fmean(error*error for error in errors)) if errors else None
    median_abs=statistics.median(abs(error) for error in errors) if errors else None
    passed=(errors and coverage>=minimum_coverage and rmse is not None and bias is not None
            and rmse<=maximum_rmse_m and abs(bias)<=maximum_bias_m)
    return {"schema_version":1,"status":"pass" if passed else "fail","samples":total,
            "valid_samples":len(errors),"coverage":coverage,"bias_m":bias,"rmse_m":rmse,
            "median_abs_error_m":median_abs,
            "thresholds":{"minimum_coverage":minimum_coverage,
                          "maximum_absolute_bias_m":maximum_bias_m,
                          "maximum_rmse_m":maximum_rmse_m}}


def main() -> None:
    parser=argparse.ArgumentParser(description="Score Nuvo depth accuracy and coverage together")
    parser.add_argument("csv"); parser.add_argument("--maximum-rmse-m",type=float,required=True)
    parser.add_argument("--maximum-bias-m",type=float,required=True); parser.add_argument("--minimum-coverage",type=float,required=True)
    parser.add_argument("--output",required=True); args=parser.parse_args()
    result=analyze(Path(args.csv),args.maximum_rmse_m,args.maximum_bias_m,args.minimum_coverage)
    output_path=Path(args.output)
    output_path.parent.mkdir(parents=True,exist_ok=True)
    encoded=json.dumps(result,sort_keys=True,indent=2,allow_nan=False)+"\n"
    output_path.write_text(encoded,encoding="utf-8")
    print(json.dumps(result,sort_keys=True,allow_nan=False))
    if result["status"]!="pass":
        raise SystemExit(1)


if __name__=="__main__": main()
