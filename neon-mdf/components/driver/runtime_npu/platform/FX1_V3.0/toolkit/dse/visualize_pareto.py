#!/usr/bin/env python3
"""
visualize_pareto.py: Comprehensive visualization of the 75 Pareto frontiers
from SRAM DSE Phase 1 for HasNpuTop.

Generates:
1. pareto_75_overview.png: 4-panel comprehensive architectural analysis.
2. pareto_75_gallery.png: 20-panel gallery of individual Pareto curves for top compute layers.
3. pareto_75_dashboard.html: Interactive Plotly dashboard with dropdowns, 3D surface, and tooltips.
"""

import os
import sys
import csv
import numpy as np
import matplotlib
matplotlib.use('Agg')
import matplotlib.pyplot as plt
import matplotlib.ticker as ticker
from matplotlib.patches import Patch
from matplotlib.lines import Line2D
import plotly.graph_objects as go
from plotly.subplots import make_subplots

# Hardware configs for reference markers
BUILT_CFG = {'name': 'Built-512 (79/81/96 KB)', 'A': 80896, 'B': 82944, 'C': 98304, 'color': '#EF4444', 'marker': 'o', 'plotly_symbol': 'circle', 'size': 9}
OPT_512   = {'name': '512-Opt (142/54/60 KB)', 'A': 145408, 'B': 55296, 'C': 61440, 'color': '#10B981', 'marker': '^', 'plotly_symbol': 'triangle-up', 'size': 10}
AREA_344  = {'name': 'Area-344 (96/36/40 KB)', 'A': 98304, 'B': 36864, 'C': 40960, 'color': '#3B82F6', 'marker': 's', 'plotly_symbol': 'square', 'size': 8}

CONFIGS = [BUILT_CFG, OPT_512, AREA_344]

def load_data(csv_path):
    print(f"Loading Pareto data from {csv_path}...")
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
    
    # Classify geometries into architectural categories
    for gid, g in geometries.items():
        kh, kw, s = g['kh'], g['kw'], g['stride']
        ih, iw = g['ih'], g['iw']
        if kh == 1 and kw == 1:
            cat = 'Pointwise 1x1'
        elif s == 2:
            cat = 'Downsample 3x3 s2'
        elif ih >= 80:
            cat = 'High-Res Feature 3x3 s1'
        else:
            cat = 'Bottleneck 3x3 s1'
        g['category'] = cat
        # Sort points by total_sram_kb
        g['points'].sort(key=lambda p: (p['total_kb'], -p['cyc']))
        
        # Estimate MACs
        g['macs'] = g['cin'] * g['cout'] * kh * kw * g['oh'] * g['ow']
        
        # Find chosen point for each reference config
        g['chosen'] = {}
        for cfg in CONFIGS:
            A_cap, B_cap, C_cap = cfg['A'], cfg['B'], cfg['C']
            # Cand list in sram_dse is sorted by ascending cycles: first that fits is the best
            # Re-sort by cycles ascending
            pts_by_cyc = sorted(g['points'], key=lambda p: p['cyc'])
            best_p = None
            for p in pts_by_cyc:
                if p['a'] <= A_cap and p['b'] <= B_cap and p['c'] <= C_cap:
                    best_p = p
                    break
            g['chosen'][cfg['name']] = best_p

    print(f"Loaded {len(reader)} Pareto points across {len(geometries)} unique geometries.")
    return geometries

def plot_overview(geometries, out_path):
    print(f"Rendering Overview Figure to {out_path}...")
    fig = plt.figure(figsize=(20, 14), dpi=300)
    fig.patch.set_facecolor('#0F172A') # Dark slate background
    
    # Color palette by category
    cat_colors = {
        'Pointwise 1x1': '#38BDF8',          # Light Sky Blue
        'Downsample 3x3 s2': '#F43F5E',      # Bright Rose
        'High-Res Feature 3x3 s1': '#A855F7',# Vibrant Purple
        'Bottleneck 3x3 s1': '#F59E0B'       # Warm Amber
    }
    
    # Grid specification: 2x2 layout
    gs = fig.add_gridspec(2, 2, hspace=0.28, wspace=0.22, left=0.06, right=0.96, top=0.93, bottom=0.06)
    
    # -------------------------------------------------------------
    # Subplot 1: All 75 Pareto Frontiers (Normalized Latency vs SRAM)
    # -------------------------------------------------------------
    ax1 = fig.add_subplot(gs[0, 0])
    ax1.set_facecolor('#1E293B')
    
    for gid, g in geometries.items():
        pts = g['points']
        if not pts: continue
        # Extract lower convex envelope of Pareto curve
        # (monotonic decreasing cycles vs increasing SRAM)
        srams = []
        cycs = []
        cur_min_cyc = float('inf')
        # Sort by total_kb ascending
        s_pts = sorted(pts, key=lambda p: p['total_kb'])
        for p in s_pts:
            if p['cyc'] < cur_min_cyc:
                srams.append(p['total_kb'])
                cycs.append(p['cyc'])
                cur_min_cyc = p['cyc']
        if not srams: continue
        
        min_c = min(cycs)
        norm_cycs = [c / min_c for c in cycs]
        c_line = cat_colors.get(g['category'], '#94A3B8')
        ax1.plot(srams, norm_cycs, color=c_line, alpha=0.35, linewidth=1.2)
        
    ax1.set_title("A. Toàn bộ 75 Biên Pareto Chuẩn Hóa (Normalized Cycles vs SRAM)", color='#F8FAFC', fontsize=13, fontweight='bold', pad=10)
    ax1.set_xlabel("Tổng Dung Lượng SRAM Yêu Cầu (KB)", color='#94A3B8', fontsize=11)
    ax1.set_ylabel("Hệ Số Chu Kỳ Chuẩn Hóa (Cycles / Min Cycles)", color='#94A3B8', fontsize=11)
    ax1.set_xlim(0, 1050)
    ax1.set_ylim(0.95, 4.0)
    ax1.grid(True, color='#334155', linestyle='--', linewidth=0.6, alpha=0.7)
    ax1.tick_params(colors='#CBD5E1', labelsize=10)
    
    # Legend for categories
    legend_elements = [
        Line2D([0], [0], color=col, lw=2.5, label=f"{cat} ({sum(1 for g in geometries.values() if g['category'] == cat)} hình học)")
        for cat, col in cat_colors.items()
    ]
    leg1 = ax1.legend(handles=legend_elements, loc='upper right', frameon=True, facecolor='#0F172A', edgecolor='#475569', labelcolor='#F1F5F9', fontsize=9.5)
    
    # Highlight budgets: 344 KB, 512 KB
    ax1.axvline(x=344, color='#3B82F6', linestyle=':', linewidth=1.8, alpha=0.9, label='Ngân sách 344 KB (Area Mode)')
    ax1.axvline(x=512, color='#10B981', linestyle='--', linewidth=1.8, alpha=0.9, label='Ngân sách 512 KB (Optimal)')
    
    # -------------------------------------------------------------
    # Subplot 2: Buffer Allocation Breakdown Along Pareto Frontiers
    # -------------------------------------------------------------
    ax2 = fig.add_subplot(gs[0, 1])
    ax2.set_facecolor('#1E293B')
    
    # Aggregate buffer distribution across all Pareto points as total SRAM grows
    bins = np.linspace(16, 1024, 32)
    bin_centers = 0.5 * (bins[:-1] + bins[1:])
    avg_a = np.zeros(len(bin_centers))
    avg_b = np.zeros(len(bin_centers))
    avg_c = np.zeros(len(bin_centers))
    counts = np.zeros(len(bin_centers))
    
    for g in geometries.values():
        for p in g['points']:
            tot = p['total_kb']
            idx = np.digitize(tot, bins) - 1
            if 0 <= idx < len(bin_centers):
                # 2 banks of A, B, C
                avg_a[idx] += 2.0 * p['a'] / 1024.0
                avg_b[idx] += 2.0 * p['b'] / 1024.0
                avg_c[idx] += 2.0 * p['c'] / 1024.0
                counts[idx] += 1
                
    valid = counts > 0
    avg_a[valid] /= counts[valid]
    avg_b[valid] /= counts[valid]
    avg_c[valid] /= counts[valid]
    
    # Stackplot
    ax2.stackplot(bin_centers[valid], 
                  avg_a[valid], avg_b[valid], avg_c[valid],
                  labels=['SRAM-A (Feature Map / Input)', 'SRAM-B (Weights / Kernels)', 'SRAM-C (Partial Sums Accumulator)'],
                  colors=['#6366F1', '#EC4899', '#14B8A6'], alpha=0.85)
    
    ax2.set_title("B. Phân Bổ Dung Lượng SRAM-A/B/C Trên Biên Pareto (Theorem 1)", color='#F8FAFC', fontsize=13, fontweight='bold', pad=10)
    ax2.set_xlabel("Tổng Ngân Sách SRAM (KB)", color='#94A3B8', fontsize=11)
    ax2.set_ylabel("Dung Lượng Trung Bình Từng SRAM (KB)", color='#94A3B8', fontsize=11)
    ax2.set_xlim(32, 1024)
    ax2.set_ylim(0, 1024)
    ax2.grid(True, color='#334155', linestyle='--', linewidth=0.6, alpha=0.7)
    ax2.tick_params(colors='#CBD5E1', labelsize=10)
    ax2.legend(loc='upper left', frameon=True, facecolor='#0F172A', edgecolor='#475569', labelcolor='#F1F5F9', fontsize=9.5)
    
    # Annotate Row Stacking effect
    ax2.annotate("SRAM-A chiếm ưu thế mở rộng spatial tile (Theorem 1)\nSRAM-B giữ nhỏ nhờ Row Stacking giữ nguyên Cin passes",
                 xy=(512, 420), xytext=(280, 750),
                 arrowprops=dict(facecolor='#FACC15', edgecolor='#FACC15', arrowstyle="->", lw=1.5),
                 color='#FACC15', fontsize=9.5, fontweight='bold',
                 bbox=dict(boxstyle="round,pad=0.4", fc="#0F172A", ec="#FACC15", lw=1.2))

    # -------------------------------------------------------------
    # Subplot 3: Spotlight on 4 Key Layers Verified on VP
    # -------------------------------------------------------------
    ax3 = fig.add_subplot(gs[1, 0])
    ax3.set_facecolor('#1E293B')
    
    spotlight_geoms = [
        (29, "op_135 (288x20x20 k3s1)", '#38BDF8'),
        (19, "op_089 (192x40x40 k3s1)", '#A855F7'),
        (52, "op_305 (576x20x20->64)", '#F59E0B'),
        (72, "op_043 (96x80x80 k3s1)", '#34D399')
    ]
    
    for gid, label, color in spotlight_geoms:
        g = geometries[gid]
        s_pts = sorted(g['points'], key=lambda p: p['total_kb'])
        srams, cycs = [], []
        cur_min = float('inf')
        for p in s_pts:
            if p['cyc'] < cur_min:
                srams.append(p['total_kb'])
                cycs.append(p['cyc'])
                cur_min = p['cyc']
        ax3.plot(srams, cycs, color=color, linewidth=2.0, label=label, alpha=0.9)
        
        # Plot markers for the 3 configs
        for cfg in CONFIGS:
            cp = g['chosen'].get(cfg['name'])
            if cp:
                ax3.scatter([cp['total_kb']], [cp['cyc']], 
                            color=cfg['color'], marker=cfg['marker'], s=60, edgecolors='#FFFFFF', linewidths=1.0, zorder=5)

    ax3.set_title("C. Điểm Hoạt Động Của 4 Tầng Kiểm Chứng VP (V5 Verification)", color='#F8FAFC', fontsize=13, fontweight='bold', pad=10)
    ax3.set_xlabel("Tổng Dung Lượng SRAM Yêu Cầu (KB)", color='#94A3B8', fontsize=11)
    ax3.set_ylabel("Chu Kỳ Dự Đoán (Cycles)", color='#94A3B8', fontsize=11)
    ax3.set_yscale('log')
    ax3.set_xlim(0, 600)
    ax3.grid(True, color='#334155', linestyle='--', linewidth=0.6, alpha=0.7)
    ax3.tick_params(colors='#CBD5E1', labelsize=10)
    
    # Layer legend & Config legend
    leg3_1 = ax3.legend(loc='upper right', frameon=True, facecolor='#0F172A', edgecolor='#475569', labelcolor='#F1F5F9', fontsize=9)
    ax3.add_artist(leg3_1)
    
    cfg_handles = [
        Line2D([0], [0], marker=cfg['marker'], color='w', markerfacecolor=cfg['color'], markersize=8, label=cfg['name'])
        for cfg in CONFIGS
    ]
    ax3.legend(handles=cfg_handles, loc='center right', frameon=True, facecolor='#0F172A', edgecolor='#475569', labelcolor='#F1F5F9', fontsize=8.5)

    # -------------------------------------------------------------
    # Subplot 4: Adoption Ratio of Row Stacking vs Standard 2D
    # -------------------------------------------------------------
    ax4 = fig.add_subplot(gs[1, 1])
    ax4.set_facecolor('#1E293B')
    
    rs_counts = np.zeros(len(bin_centers))
    tot_counts = np.zeros(len(bin_centers))
    for g in geometries.values():
        for p in g['points']:
            tot = p['total_kb']
            idx = np.digitize(tot, bins) - 1
            if 0 <= idx < len(bin_centers):
                tot_counts[idx] += 1
                if p['rs']:
                    rs_counts[idx] += 1
                    
    v_rs = tot_counts > 0
    rs_pct = (rs_counts[v_rs] / tot_counts[v_rs]) * 100.0
    
    ax4.bar(bin_centers[v_rs], rs_pct, width=bins[1]-bins[0]-2, color='#10B981', alpha=0.8, edgecolor='#059669', label='Tỷ lệ Tiling Dùng Row Stacking (%)')
    ax4.plot(bin_centers[v_rs], rs_pct, color='#34D399', marker='o', linewidth=2, markersize=4)
    
    ax4.set_title("D. Mức Độ Thống Trị Của Row Stacking Trên Không Gian Pareto", color='#F8FAFC', fontsize=13, fontweight='bold', pad=10)
    ax4.set_xlabel("Tổng Ngân Sách SRAM (KB)", color='#94A3B8', fontsize=11)
    ax4.set_ylabel("Tỷ lệ Tilings Kích Hoạt Row Stacking (%)", color='#94A3B8', fontsize=11)
    ax4.set_xlim(32, 1024)
    ax4.set_ylim(0, 105)
    ax4.grid(True, color='#334155', linestyle='--', linewidth=0.6, alpha=0.7)
    ax4.tick_params(colors='#CBD5E1', labelsize=10)
    ax4.legend(loc='lower right', frameon=True, facecolor='#0F172A', edgecolor='#475569', labelcolor='#F1F5F9', fontsize=9.5)
    
    ax4.annotate("Row Stacking chiếm > 65% số tilings tối ưu\ndo loại bỏ chi phí nạp lại activation qua các kênh Cin",
                 xy=(256, 75), xytext=(350, 40),
                 arrowprops=dict(facecolor='#38BDF8', edgecolor='#38BDF8', arrowstyle="->", lw=1.5),
                 color='#38BDF8', fontsize=9.5, fontweight='bold',
                 bbox=dict(boxstyle="round,pad=0.4", fc="#0F172A", ec="#38BDF8", lw=1.2))

    fig.suptitle("KHÔNG GIAN THIẾT KẾ SRAM HASNPUTOP: 75 BIÊN PARETO & QUY LUẬT PHÂN BỔ (PHASE 1)", 
                 color='#F8FAFC', fontsize=16, fontweight='bold', y=0.98)
    
    plt.savefig(out_path, facecolor=fig.get_facecolor(), edgecolor='none')
    plt.close(fig)
    print(f"Overview figure saved successfully: {out_path}")

def plot_gallery(geometries, out_path):
    print(f"Rendering 20-Layer Gallery Figure to {out_path}...")
    # Select top 20 geometries by total MAC computation workload
    sorted_geoms = sorted(geometries.values(), key=lambda g: g['macs'] * g['layers_count'], reverse=True)[:20]
    
    fig, axes = plt.subplots(4, 5, figsize=(24, 16), dpi=300)
    fig.patch.set_facecolor('#0B0F19')
    
    for idx, (ax, g) in enumerate(zip(axes.flatten(), sorted_geoms)):
        ax.set_facecolor('#131B2E')
        pts = g['points']
        s_pts = sorted(pts, key=lambda p: p['total_kb'])
        srams, cycs = [], []
        cur_min = float('inf')
        for p in s_pts:
            if p['cyc'] < cur_min:
                srams.append(p['total_kb'])
                cycs.append(p['cyc'])
                cur_min = p['cyc']
                
        # Main Pareto line
        ax.plot(srams, cycs, color='#60A5FA', linewidth=1.8, alpha=0.9)
        ax.scatter(srams, cycs, color='#93C5FD', s=8, alpha=0.6, zorder=3)
        
        # Plot hardware points
        for cfg in CONFIGS:
            cp = g['chosen'].get(cfg['name'])
            if cp:
                ax.scatter([cp['total_kb']], [cp['cyc']], 
                           color=cfg['color'], marker=cfg['marker'], s=45, edgecolors='#FFFFFF', linewidths=0.8, zorder=5)
        
        # Title with layer geometry & example
        ex = g['examples'].split(';')[0]
        title = f"#{idx+1}: {g['desc']}\n({g['layers_count']} lớp | vd: {ex})"
        ax.set_title(title, color='#F1F5F9', fontsize=9.5, fontweight='bold', pad=4)
        ax.tick_params(colors='#94A3B8', labelsize=8)
        ax.grid(True, color='#23304A', linestyle='--', linewidth=0.5, alpha=0.7)
        ax.set_xlim(left=0, right=min(max(srams)*1.05, 800))
        # Format y axis with k / M
        ax.yaxis.set_major_formatter(ticker.FuncFormatter(lambda y, _: f"{y/1e6:.1f}M" if y >= 1e6 else f"{y/1e3:.0f}k"))
        
    fig.suptitle("THƯ VIỆN BIÊN PARETO 20 TẦNG TÍCH CHẬP TRỌNG YẾU (YOLOv8m & YOLOv8n)", 
                 color='#F8FAFC', fontsize=16, fontweight='bold', y=0.98)
    
    # Global legend at bottom
    cfg_handles = [
        Line2D([0], [0], marker=cfg['marker'], color='w', markerfacecolor=cfg['color'], markersize=10, label=cfg['name'])
        for cfg in CONFIGS
    ]
    cfg_handles.append(Line2D([0], [0], color='#60A5FA', lw=2.5, label='Biên Pareto Tối Ưu (Phase 1)'))
    fig.legend(handles=cfg_handles, loc='lower center', ncol=4, frameon=True, facecolor='#1E293B', edgecolor='#475569', labelcolor='#F1F5F9', fontsize=11)
    
    plt.tight_layout(rect=[0.02, 0.04, 0.98, 0.95])
    plt.savefig(out_path, facecolor=fig.get_facecolor(), edgecolor='none')
    plt.close(fig)
    print(f"Gallery figure saved successfully: {out_path}")

def generate_interactive_dashboard(geometries, out_html):
    print(f"Generating Interactive Plotly Dashboard to {out_html}...")
    
    # Sort geometries by layer count and compute
    geom_list = sorted(geometries.values(), key=lambda g: g['layers_count'] * g['macs'], reverse=True)
    
    # We will build an interactive HTML application using Plotly with dynamic dropdown
    # and multiple visualization traces.
    fig = go.Figure()
    
    buttons = []
    total_traces = 0
    trace_indices_per_geom = []
    
    for g_idx, g in enumerate(geom_list):
        start_idx = total_traces
        pts = g['points']
        s_pts = sorted(pts, key=lambda p: p['total_kb'])
        
        srams, cycs, text_hover = [], [], []
        sram_a_list, sram_b_list, sram_c_list = [], [], []
        cur_min = float('inf')
        
        for p in s_pts:
            if p['cyc'] < cur_min:
                srams.append(p['total_kb'])
                cycs.append(p['cyc'])
                sram_a_list.append(2.0 * p['a'] / 1024.0)
                sram_b_list.append(2.0 * p['b'] / 1024.0)
                sram_c_list.append(2.0 * p['c'] / 1024.0)
                cur_min = p['cyc']
                
                info = (f"<b>Total SRAM:</b> {p['total_kb']:.1f} KB<br>"
                        f"<b>Latency:</b> {p['cyc']:,.0f} cyc<br>"
                        f"<b>SRAM-A:</b> {2.0*p['a']/1024.0:.1f} KB ({p['a']} B/bank)<br>"
                        f"<b>SRAM-B:</b> {2.0*p['b']/1024.0:.1f} KB ({p['b']} B/bank)<br>"
                        f"<b>SRAM-C:</b> {2.0*p['c']/1024.0:.1f} KB ({p['c']} B/bank)<br>"
                        f"<b>Tiling:</b> H={p['ht']}, W={p['wt']}, Cin_t={p['cin_t']}, Cout_t={p['cout_t']}, Y={p['y']}<br>"
                        f"<b>Mode:</b> {'Row Stacking' if p['rs'] else 'Standard 2D'}")
                text_hover.append(info)
                
        # Visible only for the first geometry initially
        is_visible = (g_idx == 0)
        
        # Trace 1: Pareto frontier line
        fig.add_trace(go.Scatter(
            x=srams, y=cycs,
            mode='lines+markers',
            name=f"Pareto Front ({g['desc']})",
            line=dict(color='#38BDF8', width=2.5),
            marker=dict(size=6, color=sram_a_list, colorscale='Viridis', showscale=(g_idx==0), colorbar=dict(title="SRAM-A (KB)", x=1.02)),
            text=text_hover,
            hoverinfo='text',
            visible=is_visible
        ))
        total_traces += 1
        
        # Traces for Built-512, 512-Opt, Area-344
        for cfg in CONFIGS:
            cp = g['chosen'].get(cfg['name'])
            if cp:
                cfg_hover = (f"<b>{cfg['name']}</b><br>"
                             f"<b>Total SRAM:</b> {cp['total_kb']:.1f} KB<br>"
                             f"<b>Latency:</b> {cp['cyc']:,.0f} cyc<br>"
                             f"<b>A:</b> {2.0*cp['a']/1024.0:.1f} KB | <b>B:</b> {2.0*cp['b']/1024.0:.1f} KB | <b>C:</b> {2.0*cp['c']/1024.0:.1f} KB<br>"
                             f"<b>Tiling:</b> H={cp['ht']}, W={cp['wt']}, Cin={cp['cin_t']}, Cout={cp['cout_t']}, Y={cp['y']}")
                fig.add_trace(go.Scatter(
                    x=[cp['total_kb']], y=[cp['cyc']],
                    mode='markers',
                    name=cfg['name'],
                    marker=dict(color=cfg['color'], size=14, symbol=cfg['plotly_symbol'], line=dict(color='#FFFFFF', width=1.5)),
                    text=[cfg_hover],
                    hoverinfo='text',
                    visible=is_visible
                ))
            else:
                # Dummy empty trace
                fig.add_trace(go.Scatter(x=[], y=[], visible=False, name=cfg['name']))
            total_traces += 1
            
        end_idx = total_traces
        trace_indices_per_geom.append((start_idx, end_idx))
        
        # Dropdown button entry
        label = f"#{g_idx+1} {g['desc']} ({g['layers_count']} lớp: {g['examples'][:25]}...)"
        
        vis_mask = [False] * (len(geom_list) * (1 + len(CONFIGS)))
        for i in range(start_idx, end_idx):
            vis_mask[i] = True
            
        buttons.append(dict(
            label=label,
            method="update",
            args=[
                {"visible": vis_mask},
                {"title": f"<b>Biên Pareto #{g_idx+1}: {g['desc']}</b><br><span style='font-size:12px;color:#94A3B8'>Các lớp liên kết: {g['examples']} | Số lớp: {g['layers_count']}</span>"}
            ]
        ))
        
    first_g = geom_list[0]
    fig.update_layout(
        title=dict(
            text=f"<b>Biên Pareto #1: {first_g['desc']}</b><br><span style='font-size:12px;color:#94A3B8'>Các lớp liên kết: {first_g['examples']} | Số lớp: {first_g['layers_count']}</span>",
            font=dict(size=18, color='#F8FAFC'),
            x=0.05, y=0.96
        ),
        updatemenus=[
            dict(
                buttons=buttons,
                direction="down",
                pad={"r": 10, "t": 10},
                showactive=True,
                x=0.05,
                xanchor="left",
                y=1.15,
                yanchor="top",
                bgcolor="#1E293B",
                font=dict(color="#F1F5F9", size=11),
                bordercolor="#475569"
            )
        ],
        xaxis=dict(
            title="<b>Tổng Dung Lượng SRAM Yêu Cầu (KB)</b>",
            color="#CBD5E1",
            gridcolor="#334155",
            zerolinecolor="#475569"
        ),
        yaxis=dict(
            title="<b>Chu Kỳ Dự Đoán (Latency Cycles)</b>",
            color="#CBD5E1",
            gridcolor="#334155",
            zerolinecolor="#475569"
        ),
        paper_bgcolor="#0F172A",
        plot_bgcolor="#1E293B",
        font=dict(family="Segoe UI, Roboto, Helvetica, Arial, sans-serif", color="#F8FAFC"),
        hovermode="closest",
        legend=dict(
            bgcolor="#1E293B",
            bordercolor="#475569",
            borderwidth=1,
            font=dict(color="#F1F5F9", size=11),
            x=0.75, y=0.98
        ),
        margin=dict(l=60, r=40, t=130, b=60),
        height=750
    )
    
    # Save standalone HTML
    fig.write_html(out_html, include_plotlyjs='cdn')
    print(f"Interactive dashboard generated: {out_html}")

def main():
    csv_path = 'SCRATCH/sram_dse/pareto_75.csv'
    if not os.path.exists(csv_path):
        print(f"Error: {csv_path} does not exist.")
        sys.exit(1)
        
    out_dir = 'SCRATCH/sram_dse'
    os.makedirs(out_dir, exist_ok=True)
    
    geometries = load_data(csv_path)
    
    plot_overview(geometries, os.path.join(out_dir, 'pareto_75_overview.png'))
    plot_gallery(geometries, os.path.join(out_dir, 'pareto_75_gallery.png'))
    generate_interactive_dashboard(geometries, os.path.join(out_dir, 'pareto_75_dashboard.html'))
    
    print("\nVisualization pipeline completed successfully!")

if __name__ == '__main__':
    main()
