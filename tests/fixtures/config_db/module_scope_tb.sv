// 最小可重現：set 用 int、get 用 uvm_config_int（= uvm_bitstream_t），型別不匹配。
// UVM runtime 對此完全靜默：get() 只回 0，沒有任何診斷。
module tb;
  import uvm_pkg::*;
  `include "uvm_macros.svh"

  class my_env extends uvm_component;
    `uvm_component_utils(my_env)
    function new(string name, uvm_component parent); super.new(name, parent); endfunction

    virtual function void build_phase(uvm_phase phase);
      int num_agents;
      // 讀取端用 uvm_config_db#(int)
      if (!uvm_config_db#(int)::get(this, "", "num_agents", num_agents))
        `uvm_fatal("CFG", "num_agents not set")
    endfunction
  endclass

  initial begin
    // 寫入端用 uvm_config_int，實際型別是 uvm_bitstream_t，與 int 不同
    uvm_config_int::set(null, "*", "num_agents", 4);
  end
endmodule
