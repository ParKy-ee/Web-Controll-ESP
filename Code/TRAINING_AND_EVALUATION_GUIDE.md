# คู่มือการสั่งเทรนโมเดล AI และการวัดผล (PlanKO Training & Evaluation Guide)

เอกสารนี้อธิบายขั้นตอนการใช้งานสคริปต์ [`tools/train_model.py`](tools/train_model.py) เพื่อเทรนโมเดลจำแนกท่าทางจากข้อมูล IMU (`.csv`), วิธีตรวจสอบความถูกต้อง, และวิธีอ่านค่าสถิติวัดผลจาก [`models/pose_model/evaluation.json`](models/pose_model/evaluation.json)

---

## 1. การเตรียมความพร้อมก่อนเทรน

### 1.1 เปิด Terminal ไปที่โฟลเดอร์ `Code`
```powershell
cd d:\Web-Controll-ESP-BT\Code
```

### 1.2 ติดตั้งไลบรารี Python (ทำครั้งแรกครั้งเดียว)
```powershell
pip install -r requirements-ml.txt
```
*(ไลบรารีหลักที่ใช้: `numpy`, `scikit-learn`, `joblib`)*

### 1.3 เช็กความพร้อมของไฟล์ CSV และไฟล์ตั้งค่า
ก่อนสั่งเทรนควรตรวจสอบ 3 ข้อนี้:
1. **ต้องมีอย่างน้อย 2 ท่าทาง (`action_label`) ขึ้นไป**: หากไฟล์ทั้งหมดมีท่าเดียว (เช่น มีแต่ `case_neutral`) สคริปต์จะแจ้งเตือนและหยุดทำงานเพราะไม่สามารถแยกแยะเปรียบเทียบได้
2. **ตัดไฟล์ดาวน์โหลดซ้ำออก**: หากมีไฟล์ที่ลงท้ายด้วย `(1).csv` หรือ `(2).csv` จากการกดดาวน์โหลดซ้ำในเบราว์เซอร์ ควรลบออกหรือกรองออกก่อนเทรน เพื่อไม่ให้ข้อมูลซ้ำทำให้คะแนนวัดผลคลาดเคลื่อน
3. **ชื่อตำแหน่งและชื่อท่าต้องอยู่ใน [`config/pose_labels.json`](config/pose_labels.json)**:
   - ตำแหน่งติดตั้ง (`mount_sites`) ที่รองรับ: `upper_back`, `lumbar`, `wrist`, `neck` ฯลฯ
   - ชื่อท่า (`case_labels` / `actions`): `case_neutral`, `case_flexion`, `case_extension`, `elbow_neutral`, `elbow_flexion`, `elbow_extension`, `hand_neutral`, `hand_flexion`, `hand_extension` ฯลฯ

---

## 2. คำสั่งสำหรับสั่งเทรนโมเดล (Training Commands)

### แบบที่ 1: เทรนจากไฟล์ทั้งหมดในโฟลเดอร์ `dataset/` (แนะนำ — ตัดไฟล์ซ้ำ `(1).csv` อัตโนมัติ)
รันใน PowerShell:
```powershell
$csvFiles = Get-ChildItem -Path "dataset\*.csv" | Where-Object { $_.Name -notmatch '\(\d+\)\.csv$' } | ForEach-Object { $_.FullName }
python tools\train_model.py @csvFiles --output models\pose_model
```

### แบบที่ 2: เทรนเฉพาะชุดข้อมูล 3 Nodes ล้วน (ไม่รวมไฟล์ 2 Nodes เก่าวันที่ `2026-10-25`)
```powershell
$csvFiles = Get-ChildItem -Path "dataset\*.csv" | Where-Object { $_.Name -notmatch '\(\d+\)\.csv$' -and $_.Name -notmatch '2026-10-25' } | ForEach-Object { $_.FullName }
python tools\train_model.py @csvFiles --output models\pose_model
```

### แบบที่ 3: เทรนจากโฟลเดอร์เริ่มต้น (`dataset/multinode/`)
```powershell
python tools\train_model.py --output models\pose_model
```
*(หากไม่ระบุชื่อไฟล์ต่อท้าย สคริปต์จะดึงไฟล์ `*.csv` จาก `dataset/multinode/` โดยอัตโนมัติ)*

### พารามิเตอร์เพิ่มเติมที่ปรับได้
| พารามิเตอร์ | ค่าเริ่มต้น | ความหมาย |
| :--- | :--- | :--- |
| `--output` | `models/pose_model` | โฟลเดอร์ปลายทางสำหรับบันทึก `model_bundle.joblib` และ `evaluation.json` |
| `--config` | `config/pose_labels.json` | ไฟล์กำหนดตำแหน่งติดตั้งและชื่อท่าที่อนุญาต |
| `--window` | `1.0` | ขนาดหน้าต่างเวลา (วินาที) สำหรับสกัดฟีเจอร์ (20 Hz × 1.0s = 20 แถว/หน้าต่าง) |
| `--seed` | `42` | ค่า Random Seed เพื่อให้ผลลัพธ์การแบ่ง Fold และการเทรนคงที่ทำซ้ำได้ |
| `--sampling-hz` | `sampling_hz` ใน config | อัตราที่ใช้เทรน ไฟล์ที่วัดอัตราจริงได้ต่างเกิน 15% จะถูกข้าม และแสดงใน `ignored_files` |

---

## 3. กระบวนการทำงานภายในขณะเทรน

1. **ตรวจสอบและแบ่งหน้าต่างเวลา (`tools/imu_features.py`)**:
   - ใช้หน้าต่างแบบไม่ซ้อนทับกัน (`1.0 วินาที`)
   - หากข้อมูลขาดหายเกิน `0.15 วินาที` (`gap_reset_seconds`) หรือเปลี่ยน `stream_epoch` / รีบูตบอร์ด หน้าต่างนั้นจะถูกตัดทิ้งทันที
2. **สกัดฟีเจอร์ 36 ค่าต่อตำแหน่ง (Site-Gated Features)**:
   - แกน `accel_x, y, z` (`m/s²`) และ `gyro_x, y, z` (`rad/s`): คำนวณ `mean`, `std`, `rms`, `range`, `slope_per_s` (30 ค่า)
   - ขนาดเวกเตอร์รวม `accel_magnitude` และ `gyro_magnitude`: คำนวณ `mean`, `std`, `rms` (6 ค่า)
   - แยกคอลัมน์ตามตำแหน่งติดตั้ง (`__at_upper_back`, `__at_lumbar`, `__at_wrist`) ไม่ให้แกนข้ามตำแหน่งปนกัน
3. **เปรียบเทียบ 2 อัลกอริทึมและคัดเลือกอัตโนมัติ**:
   - **SVM (RBF Kernel)**: `StandardScaler()` + `SVC(C=2.0, kernel="rbf", class_weight="balanced", probability=True)`
   - **Random Forest**: `RandomForestClassifier(n_estimators=300, max_depth=10, min_samples_leaf=2, class_weight="balanced_subsample")`
   - ระบบเลือกตัวที่ได้ค่า **Macro F1-Score สูงสุด** แล้วนำมาเทรนใหม่ด้วยข้อมูล 100% เพื่อสร้างไฟล์ใช้งานจริง

---

## 4. ไฟล์ผลลัพธ์ที่ได้หลังเทรน

เมื่อรันเสร็จ จะได้ไฟล์ 2 ไฟล์ในโฟลเดอร์ปลายทาง (เช่น `models/pose_model/`):
1. **`model_bundle.joblib`**: ไฟล์โมเดลที่เทรนเสร็จแล้ว พร้อมรายชื่อฟีเจอร์, คลาสท่าทาง, และตั้งค่าทั้งหมด สำหรับนำไปรันใน `tools/serve_model.py`
2. **`evaluation.json`**: ไฟล์รายงานผลคะแนนการวัดผล (Accuracy, Macro F1, Precision, Recall, Confusion Matrix)

---

## 5. วิธีการวัดผลและการอ่านค่าใน `evaluation.json`

### 5.1 หลักการแบ่งชุด Train / Test (`StratifiedGroupKFold`)
สคริปต์จะไม่สุ่มแบ่งแถวแบบธรรมดา (เพราะหน้าต่างเวลาที่ติดกันในรอบเดียวกันจะคล้ายกันมากจนเกิด Data Leakage) แต่จะแบ่งเป็นกลุ่มตามลำดับ:
1. ถ้ามีผู้ทดสอบ (`subject_id`) ตั้งแต่ 2 คนขึ้นไป -> แบ่งตาม **`subject_id`** (**Subject CV**) เพื่อวัดความแม่นยำกับ "คนใหม่"
2. ถ้ามีผู้ทดสอบคนเดียว -> แบ่งตาม **`session_id`** หรือ **`trial_id`** (**Trial/Session CV**)

### 5.2 ความหมายของตัวเลขสำคัญใน `evaluation.json`
| ฟิลด์ | ความหมาย |
| :--- | :--- |
| `selected_action_estimator` | ชื่อโมเดลที่ชนะการคัดเลือก (เช่น `"svm_rbf"` หรือ `"random_forest"`) |
| `action_windows` | จำนวนหน้าต่างเวลา `1.0 วินาที` ที่สมบูรณ์และผ่านการคัดกรองทั้งหมด |
| `grouped_by` | วิธีแบ่งกลุ่มทดสอบ (`"subject_id"`, `"session_id"`, หรือ `"trial_id"`) |
| `accuracy` | สัดส่วนการทายถูกทั้งหมด (คูณ 100 เป็น %) |
| `macro_f1` | ค่าเฉลี่ย F1-Score ของทุกท่าแบบถ่วงน้ำหนักเท่ากัน (**เกณฑ์หลักในการเลือกโมเดล**) |
| `per_class` | ค่า `precision`, `recall`, `f1`, และ `support` (จำนวนหน้าต่างที่ถูกทดสอบ) แยกทีละท่า |
| `confusion_matrix` | ตารางเปรียบเทียบแถว (ท่าจริง) กับคอลัมน์ (ท่าที่โมเดลทาย) ใช้ดูว่าท่าไหนมักถูกทายสลับกัน |

> **ข้อควรรู้เรื่อง `support: 0` ใน `Subject CV`:**
> หากท่าใดมีข้อมูลจากผู้ทดสอบเพียง **1 คน** (เช่น มีเฉพาะ `P01`) เมื่อแบ่ง Fold ข้ามคน ฝั่ง Train จะไม่มีท่านั้นให้เรียนรู้ สคริปต์จึงข้าม Fold นั้นไป ทำให้ `support` ของท่านั้นเป็น `0` (ส่งผลให้ `macro_f1` ดูต่ำกว่าความจริง) **วิธีแก้** คือเก็บข้อมูลแต่ละท่าอย่างน้อย **2 คนขึ้นไป (`P01`, `P02`)**

### 5.3 คำสั่งเสริมสำหรับวัดผลแบบแยกราย Node (`upper_back` / `lumbar` / `wrist`) ด้วย Trial 5-Fold CV
หากต้องการดูความแม่นยำระดับ Trial CV แยกแต่ละ Node สามารถรันคำสั่งนี้ใน PowerShell:
```powershell
@'
import glob, re, sys
from pathlib import Path
import numpy as np
from sklearn.model_selection import StratifiedGroupKFold
from sklearn.metrics import classification_report
sys.path.insert(0, 'tools')
from train_model import load_config, load_windows, make_estimator
from imu_features import feature_names

config = load_config(Path('config/pose_labels.json'))
files = [Path(p) for p in sorted(glob.glob('dataset/*.csv'))
         if not re.search(r'\(\d+\)\.csv$', p) and '2026-10-25' not in p]
windows, _ = load_windows(files, config, 1.0)
aw = [w for w in windows if w['action_label']]
sites = sorted({w['mount_site'] for w in aw})
cols = feature_names(set(sites), False, {w['body_part'] for w in aw}, {w['side'] for w in aw})
labels = np.asarray([w['action_label'] for w in aw])
groups = np.asarray([f"{w['subject_id']}_{w['session_id']}_{w['trial_id']}" for w in aw])

skf = StratifiedGroupKFold(n_splits=5, shuffle=True, random_state=42)
t_all, p_all, s_all = [], [], []
for tr, te in skf.split(np.zeros(len(labels)), labels, groups):
    est = make_estimator('svm_rbf', 42)
    X_tr = np.asarray([[aw[i]['features'].get(c, 0.0) for c in cols] for i in tr], dtype=float)
    X_te = np.asarray([[aw[i]['features'].get(c, 0.0) for c in cols] for i in te], dtype=float)
    est.fit(X_tr, labels[tr])
    t_all.extend(labels[te].tolist())
    p_all.extend(est.predict(X_te).tolist())
    s_all.extend([aw[i]['mount_site'] for i in te])

print(classification_report(t_all, p_all, digits=4))
for site in sites:
    idx = [i for i, s in enumerate(s_all) if s == site]
    acc = np.mean(np.asarray([t_all[i] for i in idx]) == np.asarray([p_all[i] for i in idx])) * 100
    print(f"Site {site}: accuracy = {acc:.2f}% (n = {len(idx)})")
'@ | python -
```

### 5.4 Hand Plank สองคลาส: แยกคน (Leave-One-Subject-Out) และให้คะแนนต่อ trial
ใช้วัดผล `hand_neutral` กับ `hand_flexion` จาก IMU หลังล่าง (lumbar) แทนการแบ่ง trial เดียวเป็นช่วงฝึกและช่วงทดสอบ
```powershell
cd tools
python evaluate_hand_plank.py
```
- แต่ละรอบฝึกจากทุกคนยกเว้นหนึ่งคน แล้วทดสอบกับคนที่ถูกกันไว้ เช่น 4 คนจะได้ 4 รอบ
- แต่ละ trial ได้คะแนนเดียว และได้ผลทำนายหนึ่งคลาส รายงาน Accuracy, Sensitivity (recall ของ `hand_flexion`), Specificity (recall ของ `hand_neutral`) พร้อมจำนวน trial ต่อคลาสและต่อคน
- เปรียบเทียบวิธีสกัดฟีเจอร์ 2 แบบบนรอบเดียวกัน
  - `window`: หน้าต่างเลื่อน 1 วินาที แบบเดียวกับหน้า Live คะแนน trial คือค่าเฉลี่ยคะแนนทุกหน้าต่าง
  - `hold_mean`: แบบ Chen et al. (2022) §2.3–2.4 คือค่าเฉลี่ยแต่ละแกนช่วงวินาทีที่ 4–7 ของการค้างท่า (t = 3.0–7.0 s, 240 จุดที่ 60 Hz) ได้หนึ่งแถวต่อ trial ต้องค้างท่าต่อเนื่องอย่างน้อย 7 วินาที
- ถ้ามีคนที่ถูกข้าม หรือมีคลาสที่ไม่เคยถูกทดสอบ รายงานจะแสดง `WARNING: Incomplete LOSO` และ `complete: false` ตัวเลขนั้นยังใช้อ้างอิงไม่ได้ ต้องเก็บทั้งสองท่าจากทุกคน
- `hold_mean` ได้ข้อมูลฝึกเพียงหนึ่งแถวต่อ trial เมื่อมีผู้ทดลองน้อย โมเดลจะเรียนรู้ได้จำกัด ควรเทียบกับ `window` บนรอบเดียวกัน
- ใช้เฉพาะข้อมูลจริง ข้อมูลเติมอิงรูปแบบไม่ถูกนำมาวัดผล
- ผลบันทึกที่ `models/hand_plank_loso/evaluation.json` และหน้า `tools/serve_hand_model.py` จะแสดงผลนี้คู่กับผลทำนายสด

| พารามิเตอร์ | ค่าเริ่มต้น | ความหมาย |
| :--- | :--- | :--- |
| `--sampling-hz` | `sampling_hz` ใน config | trial ที่อัตราจริงต่างเกิน 15% ถูกตัดออกพร้อมเหตุผล |
| `--methods` | `window hold_mean` | เลือกวิธีสกัดฟีเจอร์ |
| `--hold-start` / `--hold-end` | `3.0` / `7.0` | ช่วงวินาทีที่เฉลี่ยในวิธี `hold_mean` นับจากเริ่มค้างท่า |
| `--site` | `lumbar` | ตำแหน่ง IMU ที่วัดผล |

### 5.5 เก็บข้อมูลที่ 60 Hz
1. แก้ `-DIMU_SAMPLE_HZ=20` เป็น `60` ใน `platformio.ini` (ส่วน `[env]`) แล้ว build และแฟลชทั้ง Gateway และทุก Node
2. ตรวจอัตราจริงก่อนเก็บข้อมูล: `python tools\watch_imu_rates.py --host <broker>` ค่า seq progress คืออัตราอ่านของ Node และ delivered คืออัตราที่ผ่าน Gateway ทั้งสองค่าควรใกล้ 60 Hz
3. หลังบันทึก ดู `observed_sampling_hz` ของแต่ละ Node ใน manifest ซึ่งเป็นอัตราที่เขียนลง CSV จริง
4. ฝึกและวัดผลด้วย `--sampling-hz 60` หรือแก้ `sampling_hz` ใน `config/pose_labels.json` ไฟล์ 20 Hz จะถูกข้ามอัตโนมัติ ไม่ปนกับชุด 60 Hz

---

## 6. การทดสอบความถูกต้องและนำโมเดลไปใช้งานจริง

### 6.1 รันชุดทดสอบอัตโนมัติ (Unit Tests)
```powershell
python test\test_multinode_training.py
python test\test_model_contract.py
python test\test_hand_plank_evaluation.py
```

### 6.2 เปิดเซิร์ฟเวอร์ AI เพื่อทำนายผลแบบเรียลไทม์บนหน้าเว็บ
```powershell
python tools\serve_model.py --model models\pose_model\model_bundle.joblib --port 8765
```
จากนั้นเปิดหน้าเว็บ [`WEB/index.html`](WEB/index.html) ไปที่แท็บ **AI Live Prediction** เพื่อดูผลการทำนายท่าทางแบบสดๆ ได้ทันที
