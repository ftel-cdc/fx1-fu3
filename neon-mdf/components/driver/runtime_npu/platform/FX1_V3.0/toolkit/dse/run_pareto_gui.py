#!/usr/bin/env python3
"""
run_pareto_gui.py: Interactive Desktop GUI for exploring the 75 Pareto Frontiers
of HasNpuTop SRAM DSE (Phase 1).

Usage:
    python3 run_pareto_gui.py              # Opens Tkinter GUI (if DISPLAY is set)
    python3 run_pareto_gui.py --list       # Lists all 75 geometries with IDs
    python3 run_pareto_gui.py --geom <ID>  # Prints detailed Pareto info for a geometry
    python3 run_pareto_gui.py --help
"""

import os
import sys
import csv
import argparse

# Reference hardware configurations
BUILT_CFG = {'name': 'Built-512 (79/81/96 KB)', 'A': 80896, 'B': 82944, 'C': 98304, 'color': '#EF4444', 'marker': 'o'}
OPT_512   = {'name': '512-Opt (142/54/60 KB)', 'A': 145408, 'B': 55296, 'C': 61440, 'color': '#10B981', 'marker': '^'}
AREA_344  = {'name': 'Area-344 (96/36/40 KB)', 'A': 98304, 'B': 36864, 'C': 40960, 'color': '#3B82F6', 'marker': 's'}
CONFIGS = [BUILT_CFG, OPT_512, AREA_344]

def load_data(csv_path):
    if not os.path.exists(csv_path):
        # Check alternate paths
        alt = os.path.join(os.path.dirname(__file__), '..', '..', '..', '..', 'SCRATCH', 'sram_dse', 'pareto_75.csv')
        if os.path.exists(alt):
            csv_path = alt
        else:
            raise FileNotFoundError(f"Cannot find Pareto CSV at {csv_path}")

    with open(csv_path, mode='r', encoding='utf-8') as f:
        reader = list(csv.DictReader(f))

    geometries = {}
    for row in reader:
        gid = int(row['geom_id'])
        if gid not in geometries:
            geometries[gid] = {
                'geom_id': gid,
                'desc': row['desc'],
                'layers_count': int(row['layers_count']),
                'examples': row['layer_examples'],
                'cin': int(row['cin']),
                'ih': int(row['ih']),
                'iw': int(row['iw']),
                'cout': int(row['cout']),
                'oh': int(row['oh']),
                'ow': int(row['ow']),
                'kh': int(row['kh']),
                'kw': int(row['kw']),
                'stride': int(row['stride']),
                'points': []
            }
        
        pt = {
            'cand_idx': int(row['cand_idx']),
            'a': int(row['a_bytes']),
            'b': int(row['b_bytes']),
            'c': int(row['c_bytes']),
            'total_kb': float(row['total_sram_kb']),
            'cyc': float(row['cyc']),
            'cin_t': int(row['ct']),
            'cout_t': int(row['kt']),
            'ht': int(row['ht']),
            'wt': int(row['wt']),
            'y': int(row['y']),
            'rs': int(row['rs_used']) == 1
        }
        geometries[gid]['points'].append(pt)

    for gid, g in geometries.items():
        g['points'].sort(key=lambda p: (p['total_kb'], -p['cyc']))
        g['chosen'] = {}
        for cfg in CONFIGS:
            A_cap, B_cap, C_cap = cfg['A'], cfg['B'], cfg['C']
            pts_by_cyc = sorted(g['points'], key=lambda p: p['cyc'])
            best_p = None
            for p in pts_by_cyc:
                if p['a'] <= A_cap and p['b'] <= B_cap and p['c'] <= C_cap:
                    best_p = p
                    break
            g['chosen'][cfg['name']] = best_p

    return geometries

def print_geom_details(g):
    print("=" * 70)
    print(f"Geometry #{g['geom_id']}: {g['desc']}")
    print(f"Tensor: {g['cin']}x{g['ih']}x{g['iw']} -> {g['cout']}x{g['oh']}x{g['ow']} (Kernel {g['kh']}x{g['kw']}, Stride {g['stride']})")
    print(f"Tầng liên quan ({g['layers_count']} tầng): {g['examples']}")
    print(f"Tổng số điểm Pareto: {len(g['points'])}")
    print("-" * 70)
    print("Cấu hình chọn lọc cho các phần cứng mục tiêu:")
    for cfg in CONFIGS:
        cp = g['chosen'].get(cfg['name'])
        if cp:
            print(f"  * {cfg['name']:25s}: {cp['cyc']:>10,.0f} chu kỳ | Total SRAM: {cp['total_kb']:>5.1f} KB")
            print(f"    - SRAM Buffer: A={cp['a']} B ({2.0*cp['a']/1024:.1f} KB), B={cp['b']} B ({2.0*cp['b']/1024:.1f} KB), C={cp['c']} B ({2.0*cp['c']/1024:.1f} KB)")
            print(f"    - Tiling: H_t={cp['ht']}, W_t={cp['wt']}, Cin_t={cp['cin_t']}, Cout_t={cp['cout_t']}, Y={cp['y']} ({'RowStack' if cp['rs'] else '2D'})")
        else:
            print(f"  * {cfg['name']:25s}: KHÔNG KHẢ THI (Vượt quá dung lượng SRAM)")
    print("=" * 70)

def launch_gui(geometries):
    import tkinter as tk
    from tkinter import ttk, messagebox
    import matplotlib
    from matplotlib.backends.backend_tkagg import FigureCanvasTkAgg, NavigationToolbar2Tk
    from matplotlib.figure import Figure
    from matplotlib.lines import Line2D

    root = tk.Tk()
    root.title("HasNpuTop SRAM DSE - Thư Viện 75 Biên Pareto (Phase 1)")
    root.geometry("1200x820")
    root.configure(bg='#0F172A')

    # Top Control Frame
    ctrl_frame = tk.Frame(root, bg='#1E293B', padx=10, pady=10)
    ctrl_frame.pack(side=tk.TOP, fill=tk.X)

    tk.Label(ctrl_frame, text="Chọn Hình Học Tầng Conv (Geometry):", font=("Segoe UI", 11, "bold"), fg='#F8FAFC', bg='#1E293B').pack(side=tk.LEFT, padx=5)

    geom_options = [
        f"#{g['geom_id']:02d}: {g['desc']} ({g['layers_count']} lớp: {g['examples'][:35]}...)"
        for g in sorted(geometries.values(), key=lambda x: x['geom_id'])
    ]
    
    selected_option = tk.StringVar(value=geom_options[0])
    combo = ttk.Combobox(ctrl_frame, textvariable=selected_option, values=geom_options, width=65, state="readonly")
    combo.pack(side=tk.LEFT, padx=10)

    # Metric mode: Total SRAM, SRAM-A, SRAM-B, SRAM-C
    tk.Label(ctrl_frame, text="Trục X:", font=("Segoe UI", 10, "bold"), fg='#94A3B8', bg='#1E293B').pack(side=tk.LEFT, padx=5)
    x_mode = tk.StringVar(value="Total SRAM (KB)")
    x_combo = ttk.Combobox(ctrl_frame, textvariable=x_mode, values=["Total SRAM (KB)", "SRAM-A (KB)", "SRAM-B (KB)", "SRAM-C (KB)"], width=16, state="readonly")
    x_combo.pack(side=tk.LEFT, padx=5)

    # Info bar frame
    info_frame = tk.Frame(root, bg='#0F172A', padx=15, pady=6)
    info_frame.pack(side=tk.TOP, fill=tk.X)
    info_label = tk.Label(info_frame, text="", font=("Segoe UI", 10), fg='#38BDF8', bg='#0F172A', justify=tk.LEFT)
    info_label.pack(side=tk.LEFT)

    # Matplotlib Figure
    fig = Figure(figsize=(10, 6), dpi=100)
    fig.patch.set_facecolor('#0F172A')
    ax = fig.add_subplot(111)
    ax.set_facecolor('#1E293B')

    canvas = FigureCanvasTkAgg(fig, master=root)
    canvas.get_tk_widget().pack(side=tk.TOP, fill=tk.BOTH, expand=1)

    toolbar_frame = tk.Frame(root, bg='#1E293B')
    toolbar_frame.pack(side=tk.BOTTOM, fill=tk.X)
    toolbar = NavigationToolbar2Tk(canvas, toolbar_frame)
    toolbar.update()

    def update_plot(*args):
        opt = selected_option.get()
        gid = int(opt.split(':')[0].replace('#', ''))
        g = geometries[gid]
        
        mode = x_mode.get()
        
        ax.clear()
        ax.set_facecolor('#1E293B')
        
        pts = g['points']
        s_pts = sorted(pts, key=lambda p: p['total_kb'])
        srams, cycs = [], []
        cur_min = float('inf')
        for p in s_pts:
            if p['cyc'] < cur_min:
                if mode == "Total SRAM (KB)":
                    val = p['total_kb']
                elif mode == "SRAM-A (KB)":
                    val = 2.0 * p['a'] / 1024.0
                elif mode == "SRAM-B (KB)":
                    val = 2.0 * p['b'] / 1024.0
                else:
                    val = 2.0 * p['c'] / 1024.0
                srams.append(val)
                cycs.append(p['cyc'])
                cur_min = p['cyc']
                
        # Main Pareto line
        ax.plot(srams, cycs, color='#38BDF8', linewidth=2.2, label=f"Biên Pareto #{gid}", zorder=3)
        ax.scatter(srams, cycs, color='#7DD3FC', s=20, alpha=0.7, zorder=4)
        
        # Hardware points
        for cfg in CONFIGS:
            cp = g['chosen'].get(cfg['name'])
            if cp:
                if mode == "Total SRAM (KB)":
                    xv = cp['total_kb']
                elif mode == "SRAM-A (KB)":
                    xv = 2.0 * cp['a'] / 1024.0
                elif mode == "SRAM-B (KB)":
                    xv = 2.0 * cp['b'] / 1024.0
                else:
                    xv = 2.0 * cp['c'] / 1024.0
                ax.scatter([xv], [cp['cyc']],
                           color=cfg['color'], marker=cfg['marker'], s=90, edgecolors='#FFFFFF', linewidths=1.5,
                           label=f"{cfg['name']}: {cp['cyc']:,.0f} cyc", zorder=6)
                
        ax.set_title(f"Biên Pareto #{gid}: {g['desc']}", color='#F8FAFC', fontsize=13, fontweight='bold', pad=12)
        ax.set_xlabel(mode, color='#94A3B8', fontsize=11)
        ax.set_ylabel("Chu Kỳ Ước Lượng (Cycles)", color='#94A3B8', fontsize=11)
        ax.grid(True, color='#334155', linestyle='--', linewidth=0.7, alpha=0.7)
        ax.tick_params(colors='#CBD5E1', labelsize=10)
        
        # Format y axis
        import matplotlib.ticker as ticker
        ax.yaxis.set_major_formatter(ticker.FuncFormatter(lambda y, _: f"{y/1e6:.2f}M" if y >= 1e6 else f"{y/1e3:.0f}k"))
        
        ax.legend(loc='upper right', frameon=True, facecolor='#0F172A', edgecolor='#475569', labelcolor='#F1F5F9', fontsize=10)
        
        fig.tight_layout()
        canvas.draw()
        
        # Update text info
        b_c = g['chosen'].get(BUILT_CFG['name'])
        o_c = g['chosen'].get(OPT_512['name'])
        a_c = g['chosen'].get(AREA_344['name'])
        
        diff_str = ""
        if b_c and o_c:
            diff_pct = (o_c['cyc'] / b_c['cyc'] - 1.0) * 100.0
            diff_str = f" | Tăng tốc 512-Opt vs Built: {diff_pct:+.2f}%"
            
        info_label.config(
            text=f"Tầng: {g['desc']} | Số lớp: {g['layers_count']} | Vd: {g['examples'][:40]} | Điểm Pareto: {len(g['points'])}{diff_str}"
        )

    combo.bind("<<ComboboxSelected>>", update_plot)
    x_combo.bind("<<ComboboxSelected>>", update_plot)
    update_plot()

    root.mainloop()

def main():
    parser = argparse.ArgumentParser(description="HasNpuTop 75 Pareto Frontiers Visualizer")
    parser.add_argument('--csv', default='SCRATCH/sram_dse/pareto_75.csv', help='Path to pareto_75.csv')
    parser.add_argument('--list', action='store_true', help='List all 75 geometries and exit')
    parser.add_argument('--geom', type=int, default=None, help='Print detailed info for geometry ID')
    parser.add_argument('--gui', action='store_true', help='Force launch Tkinter GUI')
    args = parser.parse_args()

    geometries = load_data(args.csv)

    if args.list:
        print(f"Tổng hợp 75 hình học tầng Conv trong YOLOv8m & YOLOv8n:")
        for gid in sorted(geometries.keys()):
            g = geometries[gid]
            print(f"  [{gid:02d}] {g['desc']:35s} | {g['layers_count']:2d} lớp | {len(g['points']):4d} pts | Vd: {g['examples'][:35]}")
        return

    if args.geom is not None:
        if args.geom in geometries:
            print_geom_details(geometries[args.geom])
        else:
            print(f"Error: Geometry ID {args.geom} not found. Must be between 0 and {len(geometries)-1}.")
        return

    # Check DISPLAY
    display = os.environ.get('DISPLAY', '')
    if display or args.gui:
        try:
            print("Launching interactive Tkinter GUI...")
            launch_gui(geometries)
            return
        except Exception as e:
            print(f"Cannot launch Tkinter GUI ({e}). Falling back to CLI report.")

    print("\n" + "=" * 75)
    print("HasNpuTop SRAM DSE - Visualizer 75 Biên Pareto (Phase 1)")
    print("=" * 75)
    print("Hệ thống đang chạy trong môi trường không có DISPLAY trực tiếp.")
    print("Các sản phẩm trực quan hóa đồ họa cao cấp đã được tạo sẵn:")
    print("  1. Biểu đồ tổng quan 4 phân tích: SCRATCH/sram_dse/pareto_75_overview.png")
    print("  2. Thư viện 20 tầng trọng yếu:    SCRATCH/sram_dse/pareto_75_gallery.png")
    print("  3. Ứng dụng Web tương tác 75 tầng: SCRATCH/sram_dse/pareto_75_dashboard.html")
    print("\nCác lệnh xem nhanh qua CLI:")
    print("  python3 run_pareto_gui.py --list      # Liệt kê danh sách 75 hình học")
    print("  python3 run_pareto_gui.py --geom 29   # Xem chi tiết tầng op_135")
    print("  python3 run_pareto_gui.py --geom 19   # Xem chi tiết tầng op_089")
    print("=" * 75)

if __name__ == '__main__':
    main()
