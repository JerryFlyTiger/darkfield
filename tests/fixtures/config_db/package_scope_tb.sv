// 同樣的型別不匹配，但 class 放在 package 裡（UVM 的慣用寫法）
package my_pkg;
  import uvm_pkg::*;
  `include "uvm_macros.svh"

  class my_env extends uvm_component;
    `uvm_component_utils(my_env)
    function new(string name, uvm_component parent); super.new(name, parent); endfunction

    virtual function void build_phase(uvm_phase phase);
      int num_agents;
      if (!uvm_config_db#(int)::get(this, "", "num_agents", num_agents))
        `uvm_fatal("CFG", "not set")
    endfunction
  endclass

  class my_test extends uvm_component;
    `uvm_component_utils(my_test)
    function new(string name, uvm_component parent); super.new(name, parent); endfunction
    virtual function void build_phase(uvm_phase phase);
      uvm_config_int::set(this, "*", "num_agents", 4);   // uvm_bitstream_t，與 int 不同
    endfunction
  endclass
endpackage
